// Frame rate (Video > Frame rate): Off (no limit), 30, 40, 60 (the default), 72, 80, 90, 120, 144, 165, 240 or 360 frames per second, and the game's
// clock the same at every one of them. Shared by the macOS, Linux and Windows builds.
//
// How BOTW 1.8.2 keeps time (main module, runtime addresses):
//   - Its frame loop (sead GameFrameworkNx, 0x700101287c) asks for a present interval of 2 vsyncs (30 fps), 3 (20 fps)
//     after three slow frames in a row. The present (nvnQueuePresentTexture: objects.c present_pace) keeps that pace;
//     the frame loop's own vsync wait (0x7000d811fc) only runs for the first frames after start-up.
//   - ksys::VFR (the instance at [0x7001d32010]) turns that interval into the game's time step: initialised with a
//     base interval of 2, so one "delta frame" is 1/30 s. Every frame VFR::updateInterval (0x7001409230) sets the
//     interval ratio (interval / 2: 1.0 at 30 fps, 1.5 at 20 fps), and delta frame = ratio x the slowest active time
//     multiplier (slow motion), delta time = delta frame / 30. About 1600 call sites read them: the time of day
//     (TimeMgr adds its step x delta frame), the Blood Moon timer, the Havok step (the physics world is handed delta
//     time every frame), stamina, animation, AI. A few read the interval itself.
//   - The menus' input timing counts frames: holding a direction on a value steps it every 6 frames on the title
//     screen (0.2 s at 30 fps, 0.1 s at 120). The paused game (pause menu, map: the state at 0x7001cb48a4 is 2, 0
//     while playing) updates VFR twice a frame.
// So the game already runs at any frame rate as long as VFR is told how long a frame really took. Savage Wind:
//   - paces the presents at the chosen rate on a steady grid (present_pace, framepace_period_ns; Off: 360 fps at
//     most, FPS_CEILING; with VSync On or Adaptive the display's refresh rate), and skips the frame
//     loop's vsync wait (rt_frame_wait, tools/patches.py);
//   - tells VFR how long the frame really took (rt_vfr_update, inside updateInterval after the game set its ratio):
//     ratio = seconds x 30 (0.5 at 60 fps, 0.25 at 120): one period when the frames keep the pace, the measured time
//     averaged otherwise, changing by a few percent a frame at most, and whatever it gave more or less than the real
//     time is paid back over the next frames, so the game's time follows the real time. The interval follows the frame rate averaged over ~20 frames: 1
//     above ~43 fps (the game's own 60 fps branches, made for its debug viewer), 2 below ~35, 3 below ~23. A step is 1/20 s at most (ratio 1.5, the console's longest):
//     a hitch is paid back over the next frames, but frames slower than that for long (over 1/4 s owed) slow the
//     game down, as on the console, instead of taking steps big enough to break the physics;
//   - runs the menus (the title screen, the pause menu and the map) and the events (cutscenes, talks) at the chosen
//     frame rate too, as Cemu's FPS++ does: the menus' speed follows the frame's length (rt_gui_speed, below), and
//     movies are paced by their pictures' time (movie.c). SAVAGEWIND_MENU_FPS / SAVAGEWIND_EVENT_FPS hold them at a
//     rate (30: the console's; some events' waits count frames);
//   - steps the controllers' hold counters by the frame's length (CONTROLLER_STEP, below).
// Test and debug switches:
//   SAVAGEWIND_FPS=<n>             frame rate instead of the setting (0: no limit)
//   SAVAGEWIND_FRAMEPACE=0         the game's own pacing and clock (its 30 / 20 fps, as before)
//   SAVAGEWIND_MOVIE_FPS=<n>       frame rate while a movie plays (default: the chosen one, the pictures paced by
//                                  their time; with SAVAGEWIND_MOVIE_PACE=0 the movie's own; 0: the chosen one)
//   SAVAGEWIND_MENU_FPS=<n>        frame rate in the menus (default 0: the chosen one; 30: the console's)
//   SAVAGEWIND_EVENT_FPS=<n>       frame rate in the events (default 0: the chosen one; 30: the console's)
//   SAVAGEWIND_LOG_FRAMEPACE=<n>   every n clock updates: target, frame length, VFR ratio and interval
//   SAVAGEWIND_NO_CONTROLLER_STEP=1  the controllers count presented frames (as the game does)
//   SAVAGEWIND_GLIDE_DECAY=0       keep the paraglider's per-update velocity changes unscaled (guest behaviour) at
//                                  all four stick-gated sites: fsub (+0x181c / +0x1824) and their fadd mirrors;
//                                  default: scale all four by the frame ratio (experimental, confirmed in game)
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../game_place.h"
#include "../game_sites.h"
#include "../hle.h"
#include "../kernel.h"
#include "../rt.h"
#include "../settings.h"
#include "../framepace.h"
#include "../ui_layout.h"
#include "../gamelib.h"
#include "../window_size.h"

extern volatile int g_movie_playing;  // runtime/hle/movie.c: video decoders running
extern volatile int g_movie_fps;      // runtime/hle/movie.c: the playing movie's frame rate

#define VF(T, base, off) (*(T *)(uintptr_t)((base) + (off)))
#define PAUSE_STATE g_site.pause_state  // (u32: 0 playing, 2 in the pause menu or the map)

static int env_int(const char *name, int def) {
    const char *e = getenv(name);
    return e && *e ? atoi(e) : def;
}

bool framepace_on(void) {
    static int on = -1;
    if (on < 0) on = env_int("SAVAGEWIND_FRAMEPACE", 1) != 0;
    return on;
}

// ------------------------------------------------------------------ the frame rate
// The menus: the game is paused (pause menu, map), or the title screen's menu is up (screen 1 in the UI screen
// manager [screen_mgr]: +0x28 count, +0x30 screens by id).
static bool in_menu(void) {
    if (*(uint32_t *)(uintptr_t)PAUSE_STATE) return true;
    uint64_t mgr = *(uint64_t *)(uintptr_t)g_site.screen_mgr;
    return mgr && VF(uint32_t, mgr, 0x28) > 1 && VF(uint64_t, mgr, 0x30) &&
           *(uint64_t *)(uintptr_t)(VF(uint64_t, mgr, 0x30) + 8);
}

// An event is running: a cutscene, a talk, an item fanfare (ksys::evt::Manager [event_mgr]: its active event at
// +0x1d2b8, as hasActiveEvent, 1.8.2 0x7000ffa208, reads it; the time of day stands still meanwhile). Some of their
// waits count frames: the new game's opening gave Link control 2 s early at 60 fps, 3 s at 120.
static bool in_event(void) {
    uint64_t evt = *(uint64_t *)(uintptr_t)g_site.event_mgr;
    return evt && *(uint64_t *)(uintptr_t)(evt + 0x1d2b8);
}

bool framepace_in_event(void) { return in_event(); }

// The active event's name ("Demo014_0"): the event's name string, a char pointer at +0x68 to its buffer at +0x74
// (found with a probe on the new game's opening, Demo169_0). "" when there is none or it isn't in the heap.
static const char *event_name(void) {
    uint64_t evt = *(uint64_t *)(uintptr_t)g_site.event_mgr;
    uint64_t ev = evt ? *(uint64_t *)(uintptr_t)(evt + 0x1d2b8) : 0;
    if (!ev) return "";
    uint64_t s = *(uint64_t *)(uintptr_t)(ev + 0x68), top = HEAP_BASE + kernel_heap_size();
    if (s < HEAP_BASE || s + 32 > top) return "";
    const char *p = (const char *)(uintptr_t)s;
    size_t n = 0;
    while (n < 32 && p[n] >= 0x20 && p[n] < 0x7f) n++;
    return n && n < 32 && !p[n] ? p : "";
}

// Events held at the console's 30 fps whatever the chosen rate: a wait in them can miss its moment at another rate.
//   Master Kohga's entrance in the Yiga Clan hideout froze after "The strong! The burly!!" (#196, #455, #533): the picture
//   went on, the cutscene never finished. The hideout's EventTag starts Electric_Relic<WaitStable>, which calls the demo
//   Demo347_0<Appear>; the log names the event Electric_Relic for all of it. Between Kohga's lines the demo waits for
//   a trigger in his animation (Demo_WaitForASTriggerEvent), and that trigger exists only in the update in which the
//   animation crosses its frame: a wait that starts a moment later never ends. Whether it does depends on the exact rate:
//   it froze at 120 fps and with 55-70 fps, one run at about 80 fps passed, and every run at 30 played through.
//   Electric_Relic is also the Thunder Helm quest's talks in Gerudo Town, so it is held only within `r` metres of
//   Kohga's room (its x, z); r = 0: anywhere. (Demo014_0, held before, is a Yiga guard spotting Link, not Kohga.)
static const struct { const char *name; float x, z, r; } events_at_30[] = {
    {"Electric_Relic", -3481.0f, 1315.0f, 150.0f},
    {"Demo347_0", 0, 0, 0},
};

// Link is within r metres of x, z (or r is 0)
static bool link_near(float x, float z, float r) {
    if (r <= 0) return true;
    uint64_t pinfo = g_site.player_info ? *(uint64_t *)(uintptr_t)g_site.player_info : 0;
    if (!pinfo) return false;
    float dx = *(float *)(uintptr_t)(pinfo + 0x88) - x, dz = *(float *)(uintptr_t)(pinfo + 0x90) - z;
    return dx * dx + dz * dz <= r * r;
}

// The event running now is one of those (and its name, logged once per event)
static bool event_at_30(void) {
    static uint64_t last;
    uint64_t evt = *(uint64_t *)(uintptr_t)g_site.event_mgr;
    uint64_t ev = evt ? *(uint64_t *)(uintptr_t)(evt + 0x1d2b8) : 0;
    const char *name = event_name();
    // With Skip fast travel animation, starting Demo005_0 at high frame rates prolongs the load (#1812).
    // Use the console pace only until the loading screen appears. The load itself and arrival run at the chosen rate.
    bool departing = g_settings.skip_travel_anim && !strcmp(name, "Demo005_0") && !framepace_loading_ui();
    bool hold = departing;
    for (size_t i = 0; i < sizeof events_at_30 / sizeof *events_at_30; i++)
        if (!strcmp(name, events_at_30[i].name) && link_near(events_at_30[i].x, events_at_30[i].z, events_at_30[i].r))
            hold = true;
    if (ev != last && *name) {
        last = ev;
        LOG("[event] %s%s\n", name, departing ? ": at 30 fps until the loading screen" :
                                    hold ? ": at 30 fps (its waits count frames)" : "");
    }
    return hold;
}

// The game's UI screen `id` (the screen manager's array; ids as runtime/ui/game_options.mm uses them)
static uint64_t screen_at(uint32_t id) {
    uint64_t mgr = *(uint64_t *)(uintptr_t)g_site.screen_mgr;
    if (!mgr || VF(uint32_t, mgr, 0x28) <= id) return 0;
    uint64_t arr = VF(uint64_t, mgr, 0x30);
    return arr ? VF(uint64_t, arr, 8 * id) : 0;
}

static bool screen_up(uint32_t id) { return screen_at(id) != 0; }

// MessageDialog can keep drawing its close animation after the event manager clears its active event.
// Use the native layout draw conditions, which include the closing state (+0xfe == 3).
static bool screen_draws(uint64_t screen) {
    return screen && VF(uint8_t, screen, 0x100) && !VF(uint8_t, screen, 0x102) &&
           VF(uint8_t, screen, 0xfe) && VF(uint8_t, screen, 0xff) != 2;
}

bool framepace_dialogue_ui(void) {
    return screen_draws(screen_at(0x11)) || screen_draws(screen_at(0x4a)) || screen_draws(screen_at(0x4c));
}

// (screens: 1 the start screen, 0x38 its load and confirmation menus; 0x38 can also be used over a paused game)
bool framepace_title_ui(void) {
    if (*(uint32_t *)(uintptr_t)PAUSE_STATE) return false;
    return screen_up(1) || screen_up(0x38);
}
bool framepace_dlc_ui(void) { return screen_up(0x3f); }  // (screen 0x3f)

// The Game Over menu (Continue, Quit) fully up and taking buttons, as the game itself asks (1.9.0 0x7000f6e08c: +0xfe 2,
// +0xfd not negative); and the quit window over it (screen 0x39)
bool framepace_game_over_ui(void) {
    const uint64_t s = screen_at(0x30);
    return s && VF(uint8_t, s, 0xfe) == 2 && VF(int8_t, s, 0xfd) >= 0;
}
bool framepace_game_over_quit_ui(void) {
    const uint64_t s = screen_at(0x30), quit = screen_at(0x39);
    return s && quit && VF(uint8_t, s, 0xfe) == 2 && VF(uint8_t, quit, 0xfe) == 2;
}

// (screen 0x55: the loading screen with its tip, up from a load's start until its fade into the game is over)
bool framepace_loading_ui(void) { return screen_up(0x55); }
// The loading screen hides the world: not while its black fades in over it or out again (screen 0x4e, the black: 1 coming,
// 2 up, 3 going). A wider window goes to 16:9 and back behind it: at the screen's start the world narrowed before the
// black had covered it (#1243).
bool framepace_loading_black(void) {
    uint64_t black = screen_at(0x4e);
    int state = black ? VF(uint8_t, black, 0xfe) : 0;
    return framepace_loading_ui() && state != 1 && state != 3;
}
// That black fully up: of the game only the loading screen shows. From the start screen its band has already come in when
// screen 0x55 appears.
bool framepace_black_up(void) {
    uint64_t black = screen_at(0x4e);
    return black && VF(uint8_t, black, 0xfe) == 2;
}

// (pause state 2: the pause menu's pages and the map; 4 is the quick menus over the game)
bool framepace_menu_ui(void) { return *(uint32_t *)(uintptr_t)PAUSE_STATE == 2; }
bool framepace_save_load_ui(void) { return (framepace_title_ui() || framepace_menu_ui()) && screen_draws(screen_at(0x38)); }
bool framepace_map_ui(void) {
    uint64_t screen = screen_at(0x2a);
    int mode = ui_layout_map_mode(screen);
    if (mode >= 0) return mode && screen_draws(screen);
    if (!framepace_menu_ui()) return false;
    uint64_t mgr = *(uint64_t *)(uintptr_t)g_site.screen_mgr;
    if (!mgr || VF(uint32_t, mgr, 0x28) <= 0x2f) return false;
    uint64_t arr = VF(uint64_t, mgr, 0x30);
    if (!arr || VF(uint64_t, arr, 8 * 0x2f)) return false;  // inventory covers the map
    uint64_t map = VF(uint64_t, arr, 8 * 0x2a);
    return map && VF(uint8_t, map, 0xfe) == 2;  // same active map screen as pc_cursor.c
}
// The Sheikah Slate is up: the map, the runes, the album or the compendium (screen 0x2c is drawn for as long, between its
// pages too)
bool framepace_slate_ui(void) { return framepace_map_ui() || screen_draws(screen_at(0x2c)); }
bool framepace_quick_ui(void) { return *(uint32_t *)(uintptr_t)PAUSE_STATE == 4; }
// A shop's panes, where they are (#599): ShopInfo_00 over a counter, ShopBtnList5_00 / ShopBtnList20_00 and ShopBG_00
// at a merchant, ShopHorse_00 at a stable, and the list's selection box (BoxCursorTV) while one is up. The game makes
// these screens when a shop's panel opens and drops them when it closes; each is in the screen manager [screen_mgr]
// (+0x28 count, +0x30 screens) with its name at +0xd0 (the game's own string, in its module) and its layout at +0x30,
// whose root pane is at +0x18. A pane (nn::ui2d::Pane): +0x20 its children's list head, linked 8 bytes into each child
// (+0x28 the first link, +8 in a link the next), +0x58 bit 0 visible, +0x70 its global matrix (3x4, rows of 4 floats:
// x, y in layout units at +0x7c, +0x8c), +0xb8 its name. Writes up to max (x, y) pairs and returns how many.
static int shop_walk(uint64_t pane, int depth, float *xy, int n, int max, int *budget) {
    uint64_t top = HEAP_BASE + kernel_heap_size();
    if (pane < HEAP_BASE || pane + 0xd0 > top || depth > 12 || --*budget < 0 || n >= max) return n;
    if (!(VF(uint8_t, pane, 0x58) & 1)) return n;  // (hidden, with all under it)
    xy[2 * n] = VF(float, pane, 0x7c), xy[2 * n + 1] = VF(float, pane, 0x8c);
    n++;
    uint64_t head = pane + 0x20, link = VF(uint64_t, pane, 0x28);
    for (int k = 0; k < 256 && link != head && link >= HEAP_BASE && link + 16 <= top && *budget > 0; k++) {
        n = shop_walk(link - 8, depth + 1, xy, n, max, budget);
        link = VF(uint64_t, link, 8);
    }
    return n;
}

int framepace_shop_panes(float *xy, int max) {
    uint64_t mgr = *(uint64_t *)(uintptr_t)g_site.screen_mgr, top = HEAP_BASE + kernel_heap_size();
    if (!mgr) return 0;
    uint32_t count = VF(uint32_t, mgr, 0x28);
    uint64_t arr = VF(uint64_t, mgr, 0x30);
    if (!arr || arr < HEAP_BASE || arr + 8ull * count > top) return 0;
    // (the list's selection box is BoxCursorTV, a screen of its own the menus share: taken while a shop is up)
    int n = 0, budget = 2048;
    uint64_t cursor = 0;
    bool shop = false;
    for (uint32_t i = 0; i < count && i < 256; i++) {
        uint64_t sc = VF(uint64_t, arr, 8 * i);
        if (sc < HEAP_BASE || sc + 0x100 > top) continue;
        uint64_t name = VF(uint64_t, sc, 0xd0), layout = VF(uint64_t, sc, 0x30);
        if (name < GUEST_LO || name >= GUEST_HI - 16 || layout < HEAP_BASE || layout + 0x20 > top) continue;
        if (!strcmp((const char *)(uintptr_t)name, "BoxCursorTV")) cursor = layout;
        if (memcmp((const char *)(uintptr_t)name, "Shop", 4)) continue;
        shop = true;
        n = shop_walk(VF(uint64_t, layout, 0x18), 0, xy, n, max, &budget);
    }
    if (shop && cursor) n = shop_walk(VF(uint64_t, cursor, 0x18), 0, xy, n, max, &budget);
    return n;
}
bool framepace_paused(void) { return in_menu(); }

// F5 (#994): 30 fps until F5 again, over the frame rate setting, for the physics puzzles that misbehave at high frame
// rates (a chest Cryonis lifts, chains, the Sand Seal); not saved
static _Atomic bool g_cap30;
bool framepace_cap30(void) { return g_cap30; }
bool framepace_cap30_toggle(void) { return g_cap30 = !g_cap30; }

int framepace_target(void) {
    static int forced = -2, movie = -2, menu = -2, event = -2;
    if (forced == -2) forced = env_int("SAVAGEWIND_FPS", -1);
    extern bool movie_paced(void);
    if (movie == -2) movie = env_int("SAVAGEWIND_MOVIE_FPS", movie_paced() ? 0 : -1);  // (-1: the movie's own frame rate)
    if (menu == -2) menu = env_int("SAVAGEWIND_MENU_FPS", 0);
    if (event == -2) event = env_int("SAVAGEWIND_EVENT_FPS", 0);
    int fps = forced >= 0 ? forced : g_settings.fps_limit;
    if (fps < 0) fps = FPS_DEFAULT;
    if (movie != 0 && __atomic_load_n(&g_movie_playing, __ATOMIC_RELAXED) > 0) {
        int cap = movie > 0 ? movie : g_movie_fps;
        if (fps == 0 || fps > cap) fps = cap;
    }
    if (menu > 0 && (fps == 0 || fps > menu) && in_menu()) fps = menu;
    if (event > 0 && (fps == 0 || fps > event) && in_event()) fps = event;
    if (in_event() && event_at_30() && (fps == 0 || fps > 30)) fps = 30;
    if (g_cap30 && (fps == 0 || fps > 30)) fps = 30;
    return fps;
}

// No limit still stops at 360 fps: shorter steps lose precision in the game's float clocks (the time of day, 0..360,
// takes 1/30 of a minute times the step each frame: at 360 fps that is 1.2% of the value's rounding unit per frame).
// The game's clock and the menus' step stop here too (rt_vfr_update, framepace_presented): a frame rate above this
// would run the game fast.
#define FPS_CEILING 360

// With VSync On or Adaptive (FIFO), a frame rate at or over the display's refresh rate waits for the display: up to a
// refresh of delay, and with G-SYNC / FreeSync the display leaves its variable rate at the top of its range. A cap a
// little under it (refresh - refresh^2 / 3600, NVIDIA Reflex's: 59 fps at 60 Hz, 138 at 144, 224 at 240) keeps a
// G-SYNC / FreeSync display in its range, but on a display at a fixed rate, most of them, it repeats a frame every
// second or so: a hitch once a second at 59 fps on a 60 Hz monitor (#1582, #1450; a MacBook Air too). There's no telling
// a variable-rate display from here, so the cap is the refresh rate itself; SAVAGEWIND_VSYNC_MARGIN=1 puts it a little
// under (G-SYNC / FreeSync with VSync On). Fast (MAILBOX) and Off (IMMEDIATE) never wait for the display: no cap.
static double vsync_cap(void) {
    if (g_settings.vsync != VSYNC_ON && g_settings.vsync != VSYNC_ADAPTIVE) return 0;
    double hz = winsize_refresh_rate();
    static int margin = -1;
    if (margin < 0) margin = getenv("SAVAGEWIND_VSYNC_MARGIN") && atoi(getenv("SAVAGEWIND_VSYNC_MARGIN")) != 0;
    if (!margin) return hz >= 30 ? hz : 0;
    return hz >= 30 ? hz - hz * hz / 3600 : 0;
}

// A frame rate within 1% of the refresh rate divided by a whole number takes exactly that (60 on a 239.77 Hz display:
// 59.94, a picture every 4 refreshes; 30: 29.97). Otherwise the frames drift against the refreshes, and on a display
// without G-SYNC / FreeSync one in a few hundred waits a refresh less or more (a judder every few seconds). With
// G-SYNC / FreeSync it changes nothing that shows. Not with VSync Off, which doesn't wait for refreshes - unless the
// surface can't tear: on a Steam Deck (Gamescope: mailbox, fifo) Off is mailbox, and 60 fps on its 59.81 Hz screen
// dropped a picture every ~5 s, a hitch every few seconds in Alpha 6's smooth places (#1588).
extern bool vk_present_tears(void);
static double on_refresh(double fps) {
    double hz = g_settings.vsync == VSYNC_OFF && vk_present_tears() ? 0 : winsize_refresh_rate();
    if (hz < 30 || fps > hz) return fps;
    double n = round(hz / fps);
    return n >= 1 && fabs(hz / n - fps) < fps * 0.01 ? hz / n : fps;
}

// With frame generation (Video > Frame generation, vulkan/framegen.cpp) a frame is made between each two the game
// draws: the frame rate counts the presented frames, so the game draws at half of it (60 with 120 chosen).
volatile int g_fg_active;  // (vulkan/device.c: how many frames were generated for the last one drawn, 0..3)

// None are generated over the menus, the pause menu and the map included, and generation starts again a few frames
// after play goes on: those frames took the pace of the presented rate, and the game's step started at half its length
// at 144 fps (0.208 console frames instead of 0.417), then climbed back over half a second with ~70 ms owed. The
// physics solver's microsteps jumped from 1 to 9 on the way (rt_solver_steps), and Kay Noh's metal balls jumped out
// of the water after every pause at 120 fps and over (#425). So in play the count generated in play is kept until
// generation starts again; 60 frames in a row in play without any (generation turned off) let it go.
static int g_fg_play;
static int fg_count(void) {
    int n = g_fg_active;
    if (n || !g_fg_play) return n;
    extern bool menu_is_open(void);
    if (g_settings.frame_gen == FG_OFF || framepace_paused() || framepace_title_ui() || menu_is_open()) return 0;
    return g_fg_play;
}
static void fg_play_seen(void) {
    static int none;
    if (g_fg_active) g_fg_play = g_fg_active, none = 0;
    else if (g_fg_play && fg_count() && ++none > 60) g_fg_play = 0, none = 0;
}

uint64_t framepace_period_ns(void) {
    int target = framepace_target();
    double fps = target > 0 ? target : FPS_CEILING, cap = vsync_cap();
    if (cap > 0 && fps > cap) fps = cap;
    int fg = fg_count();
    double base = on_refresh(fps) / (1 + fg);
    if (fg > 0 && g_settings.fg_base_fps > 0 && base > g_settings.fg_base_fps) base = g_settings.fg_base_fps;
    return (uint64_t)(1e9 / base + 0.5);
}

// The frame loop's vsync wait: the present keeps the pace instead (1: skipped; 0: the game's own wait).
int rt_frame_wait(void) { return framepace_on(); }

// ------------------------------------------------------------------ presents
// The controllers (sead::ControllerBase::updateDerivativeParams_, 1.8.2 0x7000d9d8a0) count how long each button has
// been held, in frames: a held button's repeat starts after its delay and comes every pulse frames, and the game times
// some holds with the count. The count goes up by a step the game keeps at 1 (a float, controller_step: 1.8.2
// 0x7001c4ba40, read there only): the runtime sets it to the frame's length in console frames, so holds last as long
// as on the console.
#define CONTROLLER_STEP g_site.controller_step
static float g_step = 1;         // the last frame's length between presents, in console frames
static int g_grid_streak;        // presents in a row that kept the pace

// A loading screen up for minutes (#438: stuck after a Divine Beast's cutscene, the screen running, no error): what each
// of the game's threads waits for goes to the log, at 90 s and again at 210 s of the same loading screen, so a player's
// log shows where it stopped. SAVAGEWIND_LOAD_WATCH=<seconds> for the first dump, 0 off.
static void load_watch(uint64_t t) {
    extern void kernel_dump_threads(void);  // runtime/kernel.c
    static int first = -1;
    static uint64_t since;
    static int dumps;
    if (first < 0) first = env_int("SAVAGEWIND_LOAD_WATCH", 90);
    if (!first || !framepace_loading_ui()) { since = 0; dumps = 0; return; }
    if (!since) since = t;
    uint64_t at = (uint64_t)(first + 120 * dumps) * 1000000000ull;
    if (dumps < 2 && t - since >= at) {
        LOG("[load-watch] the loading screen has been up for %d s (event %s): the game's threads\n",
            (int)((t - since) / 1000000000ull), event_name());
        kernel_dump_threads();
        dumps++;
    }
}

static float menu_speed_mult(void) {
    if (!in_menu()) return 1.0f;
    int speed = g_settings.menu_speed;
    if (speed < 70 || speed > 300) return 1.0f;
    return speed / 100.0f;
}

void framepace_presented(uint64_t t, bool on_grid) {
    load_watch(t);
    if (!framepace_on()) return;
    static uint64_t prev;
    static double smooth;
    double s = prev && t > prev ? (t - prev) / 1e9 : 1.0 / 30;
    prev = t;
    if (s > 0.25) s = 0.25;
    smooth = smooth > 0 ? smooth + (s - smooth) * 0.25 : s;
    float step = (float)((on_grid ? s : smooth) * 30);
    float least = 30.0f / FPS_CEILING;
    g_step = step < least ? least : step > 1.5f ? 1.5f : step;
    g_grid_streak = on_grid ? g_grid_streak + 1 : 0;
    static int fixed = -1;
    if (fixed < 0) fixed = env_int("SAVAGEWIND_NO_CONTROLLER_STEP", 0);
    if (!fixed) *(float *)(uintptr_t)CONTROLLER_STEP = g_step * menu_speed_mult();
}

// The menus' speed: every frame the game sets a GUI speed to its integer interval x 0.5: 1 at 30 fps, 0.5 at 60, and
// never lower, so the menus' cursor and animations ran faster above 60 fps (and at 60 when the interval follows the
// frame rate). It becomes the frame's length in console frames, as Cemu's FPS++ does on the Wii U.
// SAVAGEWIND_NO_GUI_SPEED=1: the game's own.
float rt_gui_speed(float game) {
    static int off = -1;
    if (off < 0) off = env_int("SAVAGEWIND_NO_GUI_SPEED", 0);
    float base = off || !framepace_on() ? game : g_step;
    return base * menu_speed_mult();
}

// ------------------------------------------------------------------ the game's clock (ksys::VFR)
// VFR fields (1.8.2; the layout of zeldaret's ksys::VFR): +0x28 interval changed, +0x29 interval override on,
// +0x30 new interval ratio, +0x34 interval, +0x3c interval ratio (both read through per-core pointers).
#define VFR_CHANGED 0x28
#define VFR_OVERRIDE 0x29
#define VFR_NEW_RATIO 0x30
#define VFR_INTERVAL 0x34
#define VFR_RATIO 0x3c

static void clock_probe(uint64_t vfr);
static void log_screens(void);

// The frame's length in console frames (VFR's interval ratio as set below: 1 at 30 fps, 0.5 at 60), for game code
// patched to scale a per-update step it doesn't scale itself
static volatile float g_frame_ratio = 1;

// TimeMgr also uses the normal clock increment for its cloud accumulator. The
// native frame delta, time gates, and separate Blood Moon timer stay in the game.
uint32_t rt_day_cycle_step(uint32_t bits) {
    int length = g_settings.day_cycle_length;
    if (length <= DAY_CYCLE_DEFAULT || length > DAY_CYCLE_MAX) return bits;
    union { uint32_t u; float f; } step = { .u = bits };
    step.f /= (float)length;
    return step.u;
}

// An arrow's flight (tools/patches.py _arrow_falls, #425): straight and fast for its bow's distance, then, all at once, a
// fall at a fraction of the speed. The game looks once per update whether the arrow is past that distance, and the fall
// starts one update later. On the console an update is up to 7 m of flight: from a Royal Guard's Bow (30 m) the fall
// starts at 40.6 m. At 60 fps it started at 37 m or less, at 120 at 33.5, so arrows dropped early and landed short. Here
// the updates of the straight part count console frames, and only those that complete one look at the distance. It is the
// one the arrow would have flown at 30 fps, in whole frames at one speed each (it slows down as it flies), so the fall
// starts where it does there. An update of 1/30 s or longer keeps the game's own test.
// The fall's speed grows once per update, before the arrow moves, so shorter updates also fell less: the first one adds
// what makes the drop after n console frames the console's, n(n + 1)/2 x the gravity.
// SAVAGEWIND_ARROW_FALL=0: the game's own.
#define ARROW_RANGE 0x68   // -> float: the bow's distance (10 or less: the fall starts at once)
#define ARROW_START 0x11c  // x, y, z: where it was shot
#define ARROW_ACTOR 8
#define ARROW_SPEED 0xb4  // metres per console frame
#define ACTOR_POS 0x3a4  // x; y and z 0x10 apart (the matrix's last column)
typedef struct {
    uint64_t arrow;   // (0: free)
    uint64_t seen;    // the game's frame of its last update
    float start[3];
    float pos[3], t;  // where it was at its last update, and the console frames flown
    float step;       // that update's length, and the speed it gave: the arrow moved with them after the update
    float speed;
    float pos30[3];   // where it would be at 30 fps, at the last console frame completed
    float fall_at;    // when the fall starts (< 0: not known yet)
    int first;        // the fall's first update is to come
} ArrowFlight;
static ArrowFlight g_arrows[64];
static pthread_mutex_t g_arrows_lock = PTHREAD_MUTEX_INITIALIZER;

// 1: the fall starts with the next update, 0: not yet, -1: the game's own test
int rt_arrow_falls(uint64_t arrow) {
    static int on = -1;
    if (on < 0) on = env_int("SAVAGEWIND_ARROW_FALL", 1) != 0;
    float r = g_frame_ratio;
    if (!on || !(r > 0.01f) || r > 0.999f) return -1;
    uint64_t actor = VF(uint64_t, arrow, ARROW_ACTOR);
    float range = *(float *)(uintptr_t)VF(uint64_t, arrow, ARROW_RANGE), start[3], pos[3];
    float speed = VF(float, arrow, ARROW_SPEED);
    for (int i = 0; i < 3; i++)
        start[i] = VF(float, arrow, ARROW_START + 4 * i), pos[i] = VF(float, actor, ACTOR_POS + 0x10 * i);
    uint64_t now = framepace_game_frame();
    pthread_mutex_lock(&g_arrows_lock);
    ArrowFlight *f = NULL, *old = &g_arrows[0];
    for (int i = 0; i < 64 && !f; i++) {
        if (g_arrows[i].arrow == arrow) f = &g_arrows[i];
        else if (g_arrows[i].seen < old->seen) old = &g_arrows[i];
    }
    bool looks = true;
    if (!f || now - f->seen > 2 || memcmp(f->start, start, sizeof start)) {  // (a new flight)
        if (!f) f = old;
        *f = (ArrowFlight){.arrow = arrow, .fall_at = -1};
        memcpy(f->start, start, sizeof start);
        memcpy(f->pos30, pos, sizeof pos);
    } else {
        float t0 = f->t;
        f->t += f->step;
        looks = floorf(f->t + 0.01f) > floorf(t0 + 0.01f);
        if (looks) {
            // The speed of this console frame at 30 fps: the last update's, less what the arrow slows down in the rest of
            // a frame (the shot's first update, before it moves, already does it, for its own length)
            float x = pos[0] - f->pos[0], y = pos[1] - f->pos[1], z = pos[2] - f->pos[2];
            float moved = sqrtf(x * x + y * y + z * z), v = moved / f->step;
            v = fminf(v, f->speed - fmaxf(f->speed - speed, 0) / r * (1 - f->step));
            float k = moved > 0 ? v / moved : 0;
            f->pos30[0] += x * k, f->pos30[1] += y * k, f->pos30[2] += z * k;
        }
    }
    f->seen = now, f->step = r, f->speed = speed;
    memcpy(f->pos, pos, sizeof pos);
    if (looks && f->fall_at < 0) {
        float x = f->pos30[0] - start[0], y = f->pos30[1] - start[1], z = f->pos30[2] - start[2];
        if (range <= 10 || sqrtf(x * x + y * y + z * z) >= range) f->fall_at = floorf(f->t + 0.01f) + 1;
    }
    int falls = f->fall_at >= 0 && f->t + 1.5f * r >= f->fall_at;
    if (falls) f->first = 1;
    pthread_mutex_unlock(&g_arrows_lock);
    return falls;
}

// The fall's first update of an arrow whose fall rt_arrow_falls started
static int arrow_first_fall(uint64_t arrow) {
    int first = 0;
    pthread_mutex_lock(&g_arrows_lock);
    for (int i = 0; i < 64; i++)
        if (g_arrows[i].arrow == arrow) first = g_arrows[i].first, g_arrows[i].first = 0;
    pthread_mutex_unlock(&g_arrows_lock);
    return first;
}

// An arrow's gravity in its fall, added once per update (tools/patches.py _arrow_gravity, #144): per console frame.
// SAVAGEWIND_LOG_ARROW=1 logs each falling arrow's update (time, velocity before it).
float rt_arrow_gravity(uint64_t arrow, float g) {
    static int log = -1;
    if (log < 0) log = env_int("SAVAGEWIND_LOG_ARROW", 0);
    if (log > 0)
        LOG("[arrow] %.3f s %#llx ratio %.3f gravity %.2f velocity %.2f %.2f %.2f\n", plat_now_ns() / 1e9,
            (unsigned long long)arrow, g_frame_ratio, g, VF(float, arrow, 0x110), VF(float, arrow, 0x114),
            VF(float, arrow, 0x118));
    float r = g_frame_ratio;
    return g * (r < 1 && arrow_first_fall(arrow) ? 0.5f * (1 + r) : r);
}

// The paraglider's stick-gated update subtracts its OverSpeedDec parameter from velocity +0x181c / +0x1824 once per
// guest update, with no time step (1.9.0 0x7000c866f0 / 0x7000c867b4): above 30 fps that bleeds a windbomb launch's
// momentum ~9x faster than at 30. The subtraction is scaled by the frame's length in console frames by default;
// SAVAGEWIND_GLIDE_DECAY=0 restores the guest's unscaled subtraction. At 30 fps (ratio 1) both are the guest's own
// subtraction, bit for bit. The symmetric fix has been confirmed working in game.
float rt_glide_overspeed_dec(float v, float dec) {
    static int on = -1;
    if (on < 0) on = env_int("SAVAGEWIND_GLIDE_DECAY", 1) != 0;
    if (!on) return v - dec;
    return v - dec * g_frame_ratio;
}

// The fadd mirrors of the two sites above: when a component's target is non-positive and it has fallen to or below
// that target, the guest ADDS OverSpeedDec instead of subtracting it (1.9.0 0x7000c86718 / 0x7000c867dc). Scaling
// the addition by the frame's length makes both directions agree; without it the negative component still loses
// momentum at the raw rate while the positive one is scaled. The SAME read-once option controls all four sites:
// SAVAGEWIND_GLIDE_DECAY=0 restores the guest's unscaled addition. At 30 fps (ratio 1) both are bit for bit the
// guest's own addition. No sign/abs logic; the symmetric fix has been confirmed working in game.
float rt_glide_overspeed_add(float v, float dec) {
    static int on = -1;
    if (on < 0) on = env_int("SAVAGEWIND_GLIDE_DECAY", 1) != 0;
    if (!on) return v + dec;
    return v + dec * g_frame_ratio;
}

// Link holds on to a wall: climbing, still, or in a climbing jump. The bit the game's own check of it reads, in the
// player's state flags (1.9.0: +0xcec, bit 7); it goes off some frames after he lets go. Guest memory read as it is,
// checked to lie in the heap.
static bool link_climbing(void) {
    if (!g_site.player_info || !g_game_version || strcmp(g_game_version, "1.9.0")) return false;
    uint64_t top = HEAP_BASE + kernel_heap_size(), pinfo = *(const volatile uint64_t *)(uintptr_t)g_site.player_info;
    if (pinfo < HEAP_BASE || pinfo + 0x68 > top) return false;
    uint64_t player = *(const volatile uint64_t *)(uintptr_t)(pinfo + 0x60);
    if (player < HEAP_BASE || player + 0xcf0 > top) return false;
    return *(const volatile uint32_t *)(uintptr_t)(player + 0xcec) >> 7 & 1;
}

// Link's hold on a wall (tools/patches.py _climb_grip_still, #425): the sideways offset between him and the wall's point
// he holds that the game takes as none, 5 mm. Climbing sideways the offset is in proportion to the frame's length (15 mm
// at 30 fps, 7.6 at 60, 3.2 at 144, 1.9 at 240), and under the 5 mm that part of each step was lost: after a stop on Toto
// Sah's net he went at 0.26 m/s or stood still at 240 fps, for 0.70 at 30 and 60. Scaled to the frame (at most the
// console's), so the game's value at 30 fps. SAVAGEWIND_CLIMB_GRIP=0: the game's at every rate.
float rt_climb_grip_still(float still) {
    static int on = -1;
    if (on < 0) on = env_int("SAVAGEWIND_CLIMB_GRIP", 1) != 0;
    float r = g_frame_ratio;
    return on && r > 0 && r < 1 ? still * r : still;
}

// A switch worked by water (tools/patches.py _water_check_gap, #425): Vah Ruta's last terminal has one over its flames, and
// they go out when the water has touched it for 60 console frames on end. The water is a drop thrown every 4 of them. The
// console asks once a frame and at 30 and 60 fps the drops overlap; above, an update now and then falls between two of
// them and finds none, and the count starts again: at 120 and 240 fps it never got there (53 and 40 at most) and the
// flames stayed. So a touch lasts what is left of a console frame. The game only asks whether the number is over 0.
// SAVAGEWIND_WATER_GAP=0: as the game does it.
static struct { uint64_t check, frame; float left; } water_touch;
RT_ON_RESET(water_touch_reset) { memset(&water_touch, 0, sizeof water_touch); }
float rt_water_check_gap(uint64_t check, float touch) {
    static int on = -1;
    if (on < 0) on = env_int("SAVAGEWIND_WATER_GAP", 1) != 0;
    if (!on) return touch;
    if (touch > 0) {
        water_touch.check = check, water_touch.frame = framepace_game_frame(), water_touch.left = 1 - framepace_frame_ratio();
        return touch;
    }
    if (water_touch.check != check || water_touch.left < 0.001f) return touch;
    uint64_t frame = framepace_game_frame();
    if (frame != water_touch.frame) water_touch.left -= framepace_frame_ratio(), water_touch.frame = frame;
    return 1;
}

// A cutscene waits for a marked frame of an animation (tools/patches.py _as_trigger_wait, #196, #1979). The game sees a
// mark only in the update that passes it. Master Kohga's entrance waits three times, for the frames 2, 100 and 177 of one
// animation, with a line of text before the second and the third wait. The text takes its time in updates and in loading,
// the animation in game time: on a PC under 20 fps the text can end after the mark has passed, and that wait never ended.
// So the marks that pass in a scene are noted (_as_mark), and a wait takes the oldest that no wait has had yet: one that
// passed before the wait began ends it at once. Behind that, a wait over 120 console frames (4 s) is given up: 100 is the
// longest of the two scenes that use it. The marks come from the animations' jobs, the waits from the event's thread. SAVAGEWIND_AS_WAIT=<console frames>; 0: as the game does it.
#define AS_MARK 0x48       // the kind of mark the action waits for
#define AS_MARK_AGE 300.f  // console frames after which a mark is of no scene's wait any more
static pthread_mutex_t as_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t controller; float clock; } as_marks[16];  // oldest first
static int as_marks_n;
static float as_clock;     // console frames gone by, while a mark is kept
static struct { uint64_t action, frame; float waited; } as_wait;
RT_ON_RESET(as_wait_reset) { memset(&as_wait, 0, sizeof as_wait); as_marks_n = 0; }

static int as_wait_limit(void) {
    static int limit = -1;
    if (limit < 0) limit = env_int("SAVAGEWIND_AS_WAIT", 120), limit = limit < 0 ? 0 : limit;
    return limit;
}

static void as_mark_drop(int i) { memmove(as_marks + i, as_marks + i + 1, (--as_marks_n - i) * sizeof *as_marks); }

void rt_as_mark(uint64_t controller) {
    if (!in_event()) return;
    pthread_mutex_lock(&as_lock);
    if (!as_marks_n) as_clock = 0;
    if (as_marks_n == 16) as_mark_drop(0);
    as_marks[as_marks_n].controller = controller, as_marks[as_marks_n++].clock = as_clock;
    pthread_mutex_unlock(&as_lock);
}

// (once per game update)
static void as_marks_age(void) {
    pthread_mutex_lock(&as_lock);
    as_clock += g_frame_ratio;
    while (as_marks_n && as_clock - as_marks[0].clock > AS_MARK_AGE) as_mark_drop(0);
    pthread_mutex_unlock(&as_lock);
}

// The game's own check (1.9.0 0x70014a2b28): the first controller, moving, with a mark of the kind in this update's list.
static bool as_game_sees(uint64_t slot, uint64_t controller) {
    float rate;
    memcpy(&rate, (void *)(uintptr_t)(slot + 0x10), 4);
    if (!(rate > 0)) return false;
    int n = (int8_t)LD8(controller + 0xf7);
    for (int i = 0; i < n && i < 32; i++)
        if (LD16(controller + 0x940 + i * 0x20) == AS_MARK && LD16(controller + 0x942 + i * 0x20) & 1) return true;
    return false;
}

uint64_t rt_as_trigger_wait(uint64_t action, uint64_t animations) {
    int limit = as_wait_limit();
    if (!limit || !animations) return animations;
    uint64_t frame = framepace_game_frame();
    if (action != as_wait.action || frame > as_wait.frame + 1) as_wait.action = action, as_wait.waited = 0;
    if (frame != as_wait.frame) as_wait.waited += g_frame_ratio;
    as_wait.frame = frame;
    uint64_t list = (int32_t)LD32(animations + 0xb8) > 0 ? LD64(animations + 0xc0) : 0;
    uint64_t slot = list && (int32_t)LD32(list + 0x20) > 0 ? LD64(list + 0x28) : 0;
    uint64_t controller = slot ? LD64(slot) : 0;
    bool noted = false;
    float age = 0;
    pthread_mutex_lock(&as_lock);
    for (int i = 0; controller && !noted && i < as_marks_n; i++)
        if (as_marks[i].controller == controller) noted = true, age = as_clock - as_marks[i].clock, as_mark_drop(i);
    pthread_mutex_unlock(&as_lock);
    if (noted) {
        as_wait.action = 0;
        if (as_game_sees(slot, controller)) return animations;
        LOG("[event] a wait for an animation's mark began %.1f console frames after it passed\n", age);
        return 0;
    }
    if (as_wait.waited <= limit) return animations;
    LOG("[event] a wait for an animation's mark given up after %.0f console frames\n", as_wait.waited);
    as_wait.action = 0;
    return 0;
}

// The physics step's solver microsteps (tools/patches.py _solver_steps, #161, #425): the game asks for delta frame x 6,
// rounded (1.9.0 0x700156f930): 6 at 30 fps, 3 at 60, 2 at ~90, 1 or 2 at 120 (its delta frame wobbles around 0.25),
// 1 from ~150. Holding a cucco over his head, Link's jump (0.61-0.63 m at 30 fps) depends on that count: 2 gave 0.13-0.20,
// 3 0.25, 4 0.42, 6 0.51-0.56, 1 0.56-0.61, 10-12 0.62-0.64. And many microsteps a second keep a Magnesis door on its
// hinges: Oman Au's doors opened in 1 of 5 tries with 12 a step at 120 fps (1440 a second), and every time with 1, 6
// (720) or the game's count, also at ~190 fps. So up to ~75 fps the runtime gives 6 / sqrt(delta frame) (6 at 30, 8.5
// at 60: the door opens, the cucco 0.64), above that 1 (90 fps: cucco 0.61, 120-140: 0.59, the doors open). (The
// border is past 60 so that 60 fps, whose delta frame wobbles around 0.5, keeps one count.) 1 is too few for chains up to
// ~100 fps: at 80 and 90 the ones on Dako Tah's posts came off as the shrine loaded, and its current had no way through
// (#1864, #1063, #705); they hold with the game's 2, and with 1 from 105. So in shrines and the other interiors the game
// keeps its own count from ~75 to ~110 fps; more isn't better there (6 or 8 at 90 leave Oman Au's doors stuck in some
// tries, 1 to 4 open them), and the cucco, which 2 would hold down, is outside. Outside it keeps it too while something
// awake hangs on a chain (joints_look, #425): at 80 fps the metal block chained to a well was pulled in against it.
// While a pulley is awake and Magnesis holds nothing, the console's 6 from ~75 fps up (#425): the pans of Qua Raym's
// first scale are held by friction, and under Link the one on the left sank 0.3 m in 12 s at 30 fps, but 4 to 6 m at 90
// and 120 with the 1 or 2 it got. With 6 it sank 0.3 to 0.6 m at 90, 120 and 240 in 13 tries of 14.
// While Link climbs, the console's 6 at every rate, interiors included (#425): how far a climbing jump and plain climbing
// take him along a wall depends on the count alone. A jump up is 3.65 m with 6, 3.71 with 8, 3.77 with 1, and 4.63 to
// 4.69 with 2 or 3.
// While Magnesis holds something, the game's own count (#425): with the 8 or 9 of 60 fps Oman Au's metal door stayed shut
// in most tries when Link walked back with it; pulled closer with the D-pad it opened. With 3 it opens both ways.
// Where that count is 1 (from ~150 fps, at times from ~110), every other step gets 2: with 1 alone hinges give way to the
// pull. Vah Ruta's crank came up to 2 m off its place, tilted and jammed in most tries at 144, 165 and 240 fps, and also
// with 2 in one step of three. With 2 in every step it went round, but Oman Au's door, pulled closer with the D-pad at
// 240, stayed shut in 4 tries of 7. With 1 and 2 in turn both work, but at 240 the door still stays shut in about half the
// tries when Link walks back with it; the D-pad opens it. (The game asks once a frame.)
// SAVAGEWIND_SOLVER_STEPS=0: the game's count.
static uint64_t g_chain_frame, g_pulley_frame;  // the last frame something awake hung on one (joints_look), 0: none
static bool joint_now(const uint64_t *frame) {
    uint64_t f = __atomic_load_n(frame, __ATOMIC_RELAXED);
    return f && framepace_game_frame() - f <= 2;
}
bool magnesis_holding(void);  // runtime/hle/input.c
float rt_solver_steps(float delta_frame, float per_frame) {
    static int keep = -1;
    if (keep < 0) keep = env_int("SAVAGEWIND_SOLVER_STEPS", 1) != 0;
    if (!keep || delta_frame <= 0 || delta_frame >= 1) return delta_frame * per_frame;
    if (link_climbing()) return per_frame;
    if (magnesis_holding()) {
        static bool two;
        if (delta_frame * per_frame >= 1.5f) return delta_frame * per_frame;
        two = !two;
        return two ? 2.0f : 1.0f;
    }
    if (delta_frame >= 0.4f) return per_frame / sqrtf(delta_frame);
    if (joint_now(&g_pulley_frame)) return per_frame;
    if (delta_frame < 0.27f) return 1.0f;
    return joint_now(&g_chain_frame) || game_place_interior() ? delta_frame * per_frame : 1.0f;
}

// Keyframed bodies' turn (tools/patches.py _kf_angle, #209): the angle of a keyframed body's turn toward its target,
// 2 atan2(|xyz|, |w|) of the turn's quaternion at q (x, y, z, w) instead of the game's 2 acos(|w|), which reads turns
// under about a milliradian (a Divine Beast's floor over one 120 fps frame) as none. SAVAGEWIND_KF_ANGLE=0: the game's.
static int g_kf_angle = -1;
float rt_kf_angle(uint64_t q) {
    const float *v = (const float *)(uintptr_t)q;
    if (g_kf_angle < 0) g_kf_angle = env_int("SAVAGEWIND_KF_ANGLE", 1) != 0;
    float w = fabsf(v[3]);
    if (!g_kf_angle) return w >= 1.0f ? 0.0f : 2.0f * acosf(w);
    return 2.0f * atan2f(sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]), w);
}

// Havok's deactivation at the console's pace (tools/patches.py _phys_tick, _phys_motion_tick; #398). Havok judges
// whether a body has come to rest once per physics step, and the game takes one step a frame:
//   - a body's island goes to sleep after 6 checks in a row (every 4 steps; every 16 for the far one) within 2 cm (8 cm)
//     of where it was: 24 steps, 0.8 s at 30 fps and 0.07 s at 360 (hkpMotion +0xd counts them, the world's +0x3ef
//     paces the checks' flags);
//   - in its last step the solver slows a body under its deactivation class's speed by a multiplier (0.97 to 0.94) and
//     stops it under the class's sleep speed (hkpWorld + 0x314, 0x20 a class: +8 the multiplier, +0xc the sleep speed
//     as a fraction of the class's speed, 1.9.0 0x7000148834). From rest a body gains gravity x the step in a step: at
//     360 fps a twelfth of a console frame's, under the sleep speed, so it was stopped again every step.
// In Ree Dahee Shrine the ball lands rolling up the long ramp and stops for a moment before rolling back: above ~120 fps
// it fell asleep there, and never moved again (at 60 fps, as on the console, it rolls back down to its switch).
// The runtime counts console frames for each physics world (the frame's length, slow motion left out, as the arrows do)
// and lets only the steps that complete one count a check: every step at 30 fps (the console's and the game's code), one
// step in 2 at 60, one in 12 at 360. The solver's slowing and stopping go on in every step, scaled to its length r in
// console frames (at most 1): the multiplier to the power r and the sleep speed x r, since what a step adds to a body's
// speed is in proportion to its length; a body is slowed as much a second as on the console and stopped when it would be
// there, and the steps between two console frames still damp what's held between pushes (a floor switch Link stands on).
// SAVAGEWIND_PHYS_TICK=0: every step and the game's values (as before).
#define PHYS_WORLDS 8
#define PHYS_SOLVER_INFO 0x2b0  // hkpWorld: its hkpSolverInfo (what the bodies' check is handed)
#define PHYS_CLASSES 0x314      // hkpWorld: the solver's 6 deactivation classes, 0x20 bytes each
typedef struct {
    uint64_t world;    // (0: free)
    float frames;      // console frames since the last step that completed one
    int tick;          // this step completes one
    float game[6][2];  // the game's multiplier and sleep speed for each class
    float put[6][2];   // what was put there for the last step
    float put_r;       // the step length they were scaled for
} PhysWorld;
static PhysWorld g_phys[PHYS_WORLDS];
static int g_phys_tick = -1;

RT_ON_RESET(phys_tick_reset) { memset(g_phys, 0, sizeof g_phys), g_chain_frame = g_pulley_frame = 0; }

static PhysWorld *phys_world(uint64_t world, bool add) {
    for (int i = 0; i < PHYS_WORLDS; i++) {
        uint64_t w = __atomic_load_n(&g_phys[i].world, __ATOMIC_ACQUIRE);
        if (w == world) return &g_phys[i];
        uint64_t none = 0;
        if (!w && add && __atomic_compare_exchange_n(&g_phys[i].world, &none, world, false, __ATOMIC_ACQ_REL,
                                                     __ATOMIC_ACQUIRE)) {
            LOG("[phys] world %#llx: deactivation at the console's pace\n", (unsigned long long)world);
            return &g_phys[i];
        }
        if (!w && !add) return NULL;
        if (!w && none == world) return &g_phys[i];  // (another thread added it)
    }
    return NULL;
}

// The joints among this world's awake bodies that need the solver's count (rt_solver_steps): told by the class of a
// constraint's data (1.9.0). A hinge, a slider, a contact and what Link carries are other classes. On the thread that
// steps the world, in its step.
static void joints_look(uint64_t world) {
    const uint64_t ball_and_socket = 0x7001b96030ull, pulley = 0x7001b95808ull, top = HEAP_BASE + HEAP_MAX;
    if (!g_game_version || strcmp(g_game_version, "1.9.0")) return;
#define HEAP_PTR(p) ((p) >= HEAP_BASE && (p) < top && !((p) & 7))
    uint64_t islands = LD64(world + 0x40), now = framepace_game_frame();
    uint32_t n = LD32(world + 0x48);
    if (!HEAP_PTR(islands) || n > 4096) return;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t island = LD64(islands + 8 * i), bodies = HEAP_PTR(island) ? LD64(island + 0x60) : 0;
        uint32_t m = HEAP_PTR(bodies) ? LD32(island + 0x68) : 0;
        for (uint32_t k = 0; k < m && m <= 4096; k++) {
            uint64_t body = LD64(bodies + 8 * k), list = HEAP_PTR(body) ? LD64(body + 0xf8) : 0;
            uint32_t joints = HEAP_PTR(list) ? LD32(body + 0x100) & 0xffff : 0;
            for (uint32_t j = 0; j < joints && joints <= 64; j++) {
                uint64_t joint = LD64(list + 0x50 * j), data = HEAP_PTR(joint) ? LD64(joint + 0x18) : 0;
                uint64_t kind = HEAP_PTR(data) ? LD64(data) : 0;
                if (kind == ball_and_socket) __atomic_store_n(&g_chain_frame, now, __ATOMIC_RELAXED);
                else if (kind == pulley) __atomic_store_n(&g_pulley_frame, now, __ATOMIC_RELAXED);
            }
        }
    }
#undef HEAP_PTR
}

// A world's step (its deactivation counter's update): whether it completes a console frame (the counter and the
// checks go on), with the solver's slowing and stopping scaled to the step
int rt_phys_tick(uint64_t world) {
    if (g_phys_tick < 0) g_phys_tick = env_int("SAVAGEWIND_PHYS_TICK", 1) != 0;
    if (!g_phys_tick) return 1;
    PhysWorld *p = phys_world(world, true);
    if (!p) return 1;
    float r = g_frame_ratio;
    if (!(r > 0) || r > 1) r = 1;  // (a frame of 1/30 s or longer: the game's values, as on the console)
    if (r < 0.45f) joints_look(world);  // (for rt_solver_steps, which asks under 0.4)
    p->frames += r;
    int tick = p->frames >= 0.999f;
    if (tick) p->frames = fmaxf(p->frames - 1, 0);
    p->tick = tick;
    for (int i = 0; i < 6; i++) {
        float *m = (float *)(uintptr_t)(world + PHYS_CLASSES + 0x20 * i + 8);
        if (m[0] != p->put[i][0] || m[1] != p->put[i][1]) p->game[i][0] = m[0], p->game[i][1] = m[1], p->put_r = 0;
        if (r == p->put_r) continue;  // (already scaled for this length)
        m[0] = p->put[i][0] = r == 1 ? p->game[i][0] : powf(p->game[i][0], r);
        m[1] = p->put[i][1] = p->game[i][1] * r;
    }
    p->put_r = r;
    return tick;
}

// A body's deactivation check (handed the world's solver info): whether its world's step completes a console frame
int rt_phys_ticked(uint64_t solver_info) {
    PhysWorld *p = g_phys_tick > 0 ? phys_world(solver_info - PHYS_SOLVER_INFO, false) : NULL;
    return !p || p->tick;
}

// A player demo move's arrival (tools/patches.py _demo_move_arrive, #364): the move that walks Link in a cutscene ends
// when the distance left is under the body's speed, given in metres per console frame: one console frame of walking.
// Leaving the Shrine of Resurrection above ~100 fps, Link came within 0.185 m of the rail's point at its first node
// (0.169 at 120 fps, measured; rt_rail_point_radius has why the point was that close), and the walk ended halfway, Link
// standing still for the rest of the scene. The game's other end test (2 x speed x delta frame) already follows the step;
// this one now does too: one frame of walking at the frame's length, at most a console frame's, so 30 fps (and slower)
// keeps the game's test. SAVAGEWIND_DEMO_ARRIVE=0: the game's own.
float rt_demo_move_arrive(float speed, float delta_frame) {
    static int on = -1;
    if (on < 0) on = env_int("SAVAGEWIND_DEMO_ARRIVE", 1) != 0;
    if (!on || !(delta_frame > 0) || delta_frame >= 1) return speed;
    return speed * delta_frame;
}

// A player rail move's point (tools/patches.py _rail_point_radius, #364). Link walks to a point on the rail
// (PlayerRailMove, 1.9.0 0x7000c89cec), and the point moves on by half a radius whenever Link is within the radius of it.
// The radius is the delta frame the player stored that frame, in metres: 1 at 30 fps, 0.17 at 180. At a rail node the
// point starts along the next segment from rest and speeds up in the rail's own time, so the smaller the radius, the
// closer Link came to it before it got away: 0.72 x the radius at 60 fps, 0.49 at 100, and at 180 (the game's step held
// at 180 fps) 0.03 m, under the move's own end test (the distance growing again within two frames of walking), and the
// walk out of the Shrine of Resurrection ended at the rail's first node, Link standing still for the rest of the scene.
// The radius is at least the console's 1 m, so the point waits at the distance it does at 30 fps; slower than 30 fps
// keeps the game's larger one. SAVAGEWIND_RAIL_RADIUS=0: the game's own.
float rt_rail_point_radius(float radius) {
    static int on = -1;
    if (on < 0) on = env_int("SAVAGEWIND_RAIL_RADIUS", 1) != 0;
    return on && radius < 1.0f ? 1.0f : radius;
}

// The sound system's frame (tools/patches.py _snd_frame_floor, #145): the game gives it the delta frame, at least 0.5
// (a 60 fps frame), and every sound timer and fade steps by it: above 60 fps the sound's clock ran ahead of the game's
// (x1.6 at ~95 fps, x2 at 120), and the field battle music started each segment while the last one still played. The
// floor is 0.5 x the frame's length in console frames: the console's at 30 fps (slow motion floored as there), the
// frame's own length above. SAVAGEWIND_SND_FRAME_FLOOR=0: the game's 0.5.
float rt_snd_frame_floor(void) {
    static int keep = -1;
    if (keep < 0) keep = env_int("SAVAGEWIND_SND_FRAME_FLOOR", 1) != 0;
    return keep && framepace_on() ? 0.5f * g_frame_ratio : 0.5f;
}

// A sound's fade out (tools/patches.py _snd_fade_frames, #1812): the length of a frame, in seconds, that the game divides
// the fade's seconds by to count it in frames. The count is read as 30ths of a second whatever the frame rate, so a
// frame shorter than that made the fade longer: 1 s took 4 s at 120 fps, and a fast travel's loading screen, which waits
// for one, 13 s in place of 4 at a 240 fps limit. SAVAGEWIND_SND_FADE=0: the game's own.
float rt_snd_fade_frame(float seconds) {
    static int on = -1;
    if (on < 0) on = env_int("SAVAGEWIND_SND_FADE", 1) != 0;
    return on && seconds > 0 && seconds < 1.0f / 30 ? 1.0f / 30 : seconds;
}

// The step of the particles that their vertex shader moves (tools/patches.py _fx_shader_step, #1891). To draw a drop as a
// streak that shader works out its position now and one frame later, and divides the difference by the frame's length.
// When the difference is under 0.001 units it takes the whole way since the drop's birth instead, still divided by one
// frame: harmless with the console's frames, but in slow motion at 72 fps a frame is 0.02 of those, and the water that
// drips off a wet Link was drawn as lines across the screen. The step only looks ahead (the time is another constant), so
// it stays one console frame when the frame is shorter. Particles the CPU moves (kind 0) bring their real movement per
// frame and keep the real length. SAVAGEWIND_FX_STEP=0: the game's own.
float rt_fx_shader_step(float frames, unsigned kind) {
    static int on = -1;
    if (on < 0) on = env_int("SAVAGEWIND_FX_STEP", 1) != 0;
    return on && kind == 1 && frames > 0 && frames < 1.0f ? 1.0f : frames;
}

static uint64_t game_frames;  // rt_vfr_update calls: the game's frames (framepace_game_frame)
uint64_t framepace_game_frame(void) { return __atomic_load_n(&game_frames, __ATOMIC_RELAXED); }
float framepace_frame_ratio(void) {
    float r = g_frame_ratio;
    return r > 0.01f && r <= 4 ? r : 1;
}
// Experimental #305: the surf controller can still report contact on the update after takeoff at 120 fps.
// Removing its previous 11-unit boost then can cancel the jump. Protect takeoff for one console frame, with
// one impulse only. Lower rates keep the original path. This hypothesis still needs in-game validation.
// SAVAGEWIND_SURF_TAKEOFF=0 disables it; SAVAGEWIND_LOG_SURF=1 logs launch/contact/timeout transitions.
static struct {
    uint64_t controller, frame;
    float remaining;  // console frames, at most 1/30 second (not presented-frame counts)
} surf_takeoff;

static int surf_takeoff_enabled(void) {
    return framepace_on() && env_int("SAVAGEWIND_SURF_TAKEOFF", 1) != 0;
}

static void surf_takeoff_log(const char *event) {
    if (env_int("SAVAGEWIND_LOG_SURF", 0))
        LOG("[surf] %s controller %#llx frame %llu ratio %.4f grace %.4f\n", event,
            (unsigned long long)surf_takeoff.controller, (unsigned long long)surf_takeoff.frame,
            g_frame_ratio, surf_takeoff.remaining);
}

void rt_surf_contact(uint64_t controller, unsigned flags) {
    uint64_t frame = framepace_game_frame();
    if (surf_takeoff.controller != controller || frame - surf_takeoff.frame > 1 || !surf_takeoff_enabled())
        surf_takeoff.remaining = 0;
    if (surf_takeoff.remaining > 0 && frame != surf_takeoff.frame) {
        if (!(flags & 2)) {
            surf_takeoff.remaining = 0;
            surf_takeoff_log("airborne");
        } else {
            surf_takeoff.remaining -= g_frame_ratio;
            if (surf_takeoff.remaining <= 0) surf_takeoff_log("timeout");
        }
    }
    surf_takeoff.controller = controller;
    surf_takeoff.frame = frame;
}

int rt_surf_takeoff_pending(uint64_t controller) {
    return surf_takeoff_enabled() && surf_takeoff.controller == controller && surf_takeoff.remaining > 0 &&
           surf_takeoff.frame == framepace_game_frame();
}

int rt_surf_jump_request(uint64_t controller) {
    if (rt_surf_takeoff_pending(controller)) return 0;
    if (surf_takeoff_enabled() && g_frame_ratio > 0 && g_frame_ratio < 0.30f) {
        surf_takeoff.controller = controller;
        surf_takeoff.frame = framepace_game_frame();
        surf_takeoff.remaining = 1;
        surf_takeoff_log("launch");
    }
    return 1;
}

// A stale actor in the game's target manager was ignored (tools/patches.py _stale_actor_helper / _stale_actor_target,
// #391, #393): the game would have crashed on it. Logged the first five times, then each power of two.
void rt_stale_actor(void) {
    static uint32_t n;
    uint32_t k = __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED);
    if (k <= 5 || (k & (k - 1)) == 0) LOG("[game] a stale actor in the target manager was ignored (%u so far)\n", k);
}

int rt_actor_link_valid(uint64_t actor) {
    uint64_t top = HEAP_BASE + kernel_heap_size();
    if ((actor & 7) || actor < HEAP_BASE || actor + 0x578 > top) {
        rt_stale_actor();
        return 0;
    }
    uint64_t link = *(const uint64_t *)(uintptr_t)(actor + 0x570);
    if ((link & 7) || link < HEAP_BASE || link + 0x90 > top) {
        rt_stale_actor();
        return 0;
    }
    uint64_t param = *(const uint64_t *)(uintptr_t)(link + 0x88);
    if ((param & 7) || param < HEAP_BASE || param + 0x770 > top) {
        rt_stale_actor();
        return 0;
    }
    return 1;
}

// The game's frames that were presented: one step per presented frame, where game frames step twice while paused
// (output_scale.c's jitter sequence: each presented frame gets the next phase)
static uint64_t shown_frames;
uint64_t framepace_shown_frame(void) { return __atomic_load_n(&shown_frames, __ATOMIC_RELAXED); }

void rt_vfr_update(uint64_t vfr) {
    __atomic_fetch_add(&game_frames, 1, __ATOMIC_RELAXED);
    gamelib_sync();
    as_marks_age();
    {
        extern uint64_t renderer_present_count(void);
        static uint64_t presented = ~0ull;
        uint64_t n = renderer_present_count();
        if (n != presented) presented = n, __atomic_fetch_add(&shown_frames, 1, __ATOMIC_RELAXED);
    }
    extern bool nvn_timeline(void);
    if (nvn_timeline()) LOG("[tl] %.3f %x vfr\n", plat_now_ns() / 1e6, kernel_current_thread_handle());
    extern uint64_t g_fs_vfr;  // (SAVAGEWIND_FRAME_LOG=2, nvn/objects.c)
    g_fs_vfr = plat_now_ns();
    extern void freecam_frame(void);  // (hle/freecam.c)
    freecam_frame();
    extern void game_opt_tick(void);  // (runtime/game_flags.c)
    game_opt_tick();
    extern void actor_patch_tick(void);  // (runtime/services/actor_patch.c)
    actor_patch_tick();
    clock_probe(vfr);
    log_screens();
    extern void input_cam_frame(float ratio);  // runtime/hle/input.c: the mouse's motion in the frame, for the cameras
    if (!framepace_on()) {
        g_frame_ratio = VF(float, vfr, VFR_RATIO);
        input_cam_frame(VF(float, vfr, VFR_RATIO));
        return;
    }
    static uint64_t last_t;
    static double real, given;  // seconds of real time and of game time handed out (only their gap matters)
    static double smooth;       // seconds between updates, averaged over about 20
    static double last_step;    // the step handed out last, seconds (0: none yet)
    static int last_target = -1;
    static double slow = 1;     // the step in console frames, averaged over about 20 (the interval follows it)
    static uint32_t last_iv, iv = 2;
    static int log_every = -1;
    static uint64_t nframe;
    if (log_every < 0) log_every = env_int("SAVAGEWIND_LOG_FRAMEPACE", 0);
    uint64_t now = plat_now_ns();
    double s = last_t && now > last_t ? (now - last_t) / 1e9 : 1.0 / 30;
    last_t = now;
    float ratio;
    bool paused = *(uint32_t *)(uintptr_t)PAUSE_STATE != 0;
    if (paused) {
        // paused (it updates twice a frame): the frame's length between presents, nothing owed
        ratio = g_step;
        real = given = 0;
        last_target = -1;
    } else {
        fg_play_seen();
        if (s > 0.25) s = 0.25;  // (a load or a pause in a debugger: not owed)
        double period = framepace_period_ns() / 1e9;
        int target = framepace_target();
        if (target != last_target) smooth = period, last_step = 0;  // (a new pace: start from it)
        last_target = target;
        // Under a lasting ~43 fps (iv, below) a frame counts twice: the average and what is owed then follow in the time
        // they take at 60 fps. Frame by frame they needed over a second at 30, and a 30 fps lock that missed frames for
        // a moment ran the game slow and then fast for seconds (#1764). There one long frame is also owed only once:
        // what is over half a frame more stays out of the average.
        int weight = iv > 1 ? 2 : 1;
        smooth += ((weight > 1 && s > smooth * 1.5 ? smooth * 1.5 : s) - smooth) * 0.05 * weight;
        real += s;
        // The step changes slowly: the game reads some deltas a frame late, and a step that jumps between frames
        // moves the camera and Link apart (Link seemed to step back in place, seen from the side). One period once
        // the presents have kept the pace for half a second, else the average of ~20 frames; plus a fiftieth of what
        // is owed (both twice as fast under ~43 fps, above); and at most 3% away from the last step.
        double step = (g_grid_streak >= 30 ? period : smooth) + (real - given) * 0.02 * weight;
        if (last_step > 0 && step > last_step * 1.03) step = last_step * 1.03;
        if (last_step > 0 && step < last_step * 0.97) step = last_step * 0.97;
        if (step < 1.0 / FPS_CEILING) step = 1.0 / FPS_CEILING;
        if (step > 0.05) step = 0.05;
        last_step = step;
        ratio = (float)(step * 30);
    }
    {   // (testing) SAVAGEWIND_DEBUG_FIXED_STEP=<fps>: the game's step is always that frame rate's, whatever the real
        // one: its logic runs as at that rate (slower or faster than real time), for frame-rate bugs a PC can't reach
        static double fixed = -1;
        if (fixed < 0) {
            const char *e = getenv("SAVAGEWIND_DEBUG_FIXED_STEP");
            fixed = e && atof(e) > 0 ? atof(e) : 0;
            if (fixed > 0) LOG("[framepace] the game's step fixed at %.1f fps (testing)\n", fixed);
        }
        if (fixed > 0 && !paused) ratio = (float)(30.0 / fixed);
    }
    bool held = VF(uint8_t, vfr, VFR_OVERRIDE) && ratio > 1;  // (stage loading: the game asks for single steps)
    if (held) ratio = 1;
    extern bool freecam_active(void);
    extern float assists_speed_scale(float ratio, bool active);
    if (freecam_active()) ratio = 0.001f;  // (the free camera: the world nearly stops)
    bool speed_active = !paused && !held && !freecam_active() && !in_menu() && !in_event() && g_settings.game_speed != 100;
    if (speed_active) ratio = assists_speed_scale(ratio, true);
    if (!paused) {
        given += ratio / 30.0;
        if (held || speed_active || fabs(real - given) > 0.25) real = given;  // (nothing owed for a deliberate slow down)
    }
    // The interval switches some of the game's code between its 60 fps and 30 fps ways: only on a lasting change of
    // the frame rate (above ~43 fps: 1; below ~35: 2; below ~23: 3), never back and forth from one frame to the next.
    slow += (ratio - slow) * 0.05;
    if (iv == 1 && slow > 0.85) iv = 2;
    else if (iv == 2 && slow < 0.7) iv = 1;
    else if (iv == 2 && slow > 1.3) iv = 3;
    else if (iv == 3 && slow < 1.15) iv = 2;
    VF(float, vfr, VFR_RATIO) = ratio;
    VF(float, vfr, VFR_NEW_RATIO) = ratio;
    if (!paused) g_frame_ratio = ratio;
    VF(uint32_t, vfr, VFR_INTERVAL) = iv;
    VF(uint8_t, vfr, VFR_CHANGED) = last_iv && iv != last_iv;
    last_iv = iv;
    input_cam_frame(ratio);
    if (log_every > 0 && nframe++ % (uint64_t)log_every == 0) {
        uint64_t pinfo = *(uint64_t *)(uintptr_t)g_site.player_info;  // (Link's position: PlayerInfo +0x88)
        LOG("[framepace] target %d fps, %.2f ms since the last update (avg %.2f), ratio %.3f, interval %u, owed "
            "%.2f ms, Link %.3f %.3f%s\n", framepace_target(), s * 1e3, smooth * 1e3, ratio, iv, (real - given) * 1e3,
            pinfo ? VF(float, pinfo, 0x88) : 0.0f, pinfo ? VF(float, pinfo, 0x90) : 0.0f,
            g_movie_playing > 0 ? ", movie" : "");
    }
}

// ------------------------------------------------------------------ test scripts, the clock probe, the screens
// SAVAGEWIND_SCRIPT_CLOCK=1: SAVAGEWIND_INPUT and SAVAGEWIND_SHOT_AT count 30ths of a second (the console's frames)
// instead of presented frames, so one script drives the game the same way at any frame rate: each presented frame
// adds its length x 30, at most 1.5 (a load's long frames count like the console's).
static double g_script_t;  // (SAVAGEWIND_SCRIPT_CLOCK: the script frames so far)
uint64_t framepace_script_now(void) { return (uint64_t)g_script_t; }

uint64_t framepace_script_frame(uint64_t presented) {
    static int on = -1;
    double t = g_script_t;
    static uint64_t last;
    if (on < 0) on = env_int("SAVAGEWIND_SCRIPT_CLOCK", 0) != 0;
    if (!on) return presented;
    uint64_t now = plat_now_ns();
    double units = last ? (now - last) / 1e9 * 30 : 1;
    last = now;
    t += units > 1.5 ? 1.5 : units;
    g_script_t = t;
    {   // (debug) SAVAGEWIND_DUMP_DATA_AT=<frame>,...: main's .data and .bss -> build/data_<frame>.bin
        static const char *next;
        static int init;
        if (!init) init = 1, next = getenv("SAVAGEWIND_DUMP_DATA_AT");
        if (next && *next && (uint64_t)t >= strtoull(next, NULL, 10)) {
            char path[64];
            snprintf(path, sizeof path, "build/data_%llu.bin", (unsigned long long)t);
            FILE *f = fopen(path, "wb");
            if (f) fwrite((void *)(uintptr_t)g_site.main_data, 1, g_site.main_end - g_site.main_data, f), fclose(f);
            next = strchr(next, ',');
            if (next) next++;
        }
    }
    return (uint64_t)t;
}

// SAVAGEWIND_CLOCK_PROBE=<ms>: every <ms> of real time, a "[clock]" line with what the frame rate must not change:
// seconds since the probe started, frames, the game's own time (its delta frames summed, 1/30 s each, slow motion
// included), the time of day (TimeMgr, 0..360 = 24 h: one in-game minute is 0.25), Link's position and stamina
// (1000 a wheel): ksys::world::Manager [world_mgr] (+0x5c0 count, +0x5c8 its managers; [0] = TimeMgr, the time at
// +0xb8); uking::act::PlayerInfo [player_info] (+0x88 Link's position, +0xa4 the stamina).
static void clock_probe(uint64_t vfr) {
    static int every = -1;
    static uint64_t t0, next, frames;
    static double game;
    if (every < 0) every = env_int("SAVAGEWIND_CLOCK_PROBE", 0);
    if (every <= 0) return;
    frames++;
    game += VF(float, vfr, 0x98);  // (core 0's delta frame of the frame that just ended)
    uint64_t now = plat_now_ns();
    if (!t0) t0 = now, next = now;
    if (now < next) return;
    next += (uint64_t)every * 1000000ull;
    if (next < now) next = now + (uint64_t)every * 1000000ull;
    float tod = -1, pos[3] = {0, 0, 0}, stamina = -1;
    uint64_t wm = *(uint64_t *)(uintptr_t)g_site.world_mgr;
    if (wm && VF(uint32_t, wm, 0x5c0)) {
        uint64_t mgrs = VF(uint64_t, wm, 0x5c8), tm = mgrs ? *(uint64_t *)(uintptr_t)mgrs : 0;
        if (tm) tod = VF(float, tm, 0xb8);
    }
    uint64_t pinfo = *(uint64_t *)(uintptr_t)g_site.player_info;
    if (pinfo) {
        for (int i = 0; i < 3; i++) pos[i] = VF(float, pinfo, 0x88 + 4 * i);
        stamina = VF(float, pinfo, 0xa4);
    }
    LOG("[clock] t %.3f frames %llu game %.2f tod %.4f pos %.3f %.3f %.3f stamina %.1f fps %d at %.3f\n",
        (now - t0) / 1e9, (unsigned long long)frames, game, tod, pos[0], pos[1], pos[2], stamina, framepace_target(),
        now / 1e9);
}

// SAVAGEWIND_LOG_SCREENS=1: the pause state and the game's UI screens that exist (their ids), each time they change
static void log_screens(void) {
    static int on = -1;
    static char last[1024];
    if (on < 0) on = env_int("SAVAGEWIND_LOG_SCREENS", 0);
    if (!on) return;
    uint64_t mgr = *(uint64_t *)(uintptr_t)g_site.screen_mgr;
    if (!mgr) return;
    uint32_t n = VF(uint32_t, mgr, 0x28);
    uint64_t arr = VF(uint64_t, mgr, 0x30);
    char cur[1024];
    int k = snprintf(cur, sizeof cur, " (pause state %u):", *(uint32_t *)(uintptr_t)PAUSE_STATE);
    for (uint32_t i = 0; i < n && i < 256 && arr && k < (int)sizeof cur - 8; i++)
        if (*(uint64_t *)(uintptr_t)(arr + 8 * i)) k += snprintf(cur + k, sizeof cur - k, " %x", i);
    if (strcmp(cur, last)) {
        LOG("[screens]%s\n", cur);
        strcpy(last, cur);
    }
}
