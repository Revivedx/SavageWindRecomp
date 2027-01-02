// Window size (Video > Window size). The list (user, 2026-10-19), by shape: 16:9 640x360 .. 7680x4320, 21:9
// 1280x540 / 1708x720 / 1920x810 / 2134x900 / 2560x1080 / 3440x1440 / 3840x1600, 16:10 1280x800 / 1680x1050 /
// 1920x1200 / 2560x1600, 4:3 and 5:4 640x480 .. 1600x1200. Offered:
// those that fit on the window's display (its desktop size), and the desktop size itself; fullscreen also offers
// bigger ones the display has a mode for (GPU downsampling such as NVIDIA DSR adds them).
//   In a window: the window's inside is that size (in pixels), centred on its display.
//   Fullscreen: the desktop size is borderless fullscreen (no mode change), unless the display has a much faster mode
//   of that size than the desktop's (faster_mode, #623); another size the display has a mode for
//   switches the display to it (exclusive fullscreen); any other (a 21:9 size on a 16:9 display) stays borderless and
//   the game image is that size, scaled to fit the screen (winsize_virtual; runtime/nvn/vulkan/device.c). Video >
//   Fullscreen mode can make it always borderless (no mode change) or always exclusive (the desktop's size too).
// Video > Monitor: the window goes to that display (made there at start; moved there when the setting changes);
// Automatic leaves it where it is. A display that isn't connected is Automatic until it is.
// Sizes are pixels; SDL's window sizes are pixels / the display's pixel density (1 on Windows).
#include "window_size.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "hle.h"
#include "settings.h"

static const WinSize k_sizes[] = {
    {640, 360}, {960, 540}, {1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160},  // 16:9
    {5120, 2880}, {7680, 4320},
    {1280, 540}, {1708, 720}, {1920, 810}, {2134, 900}, {2560, 1080}, {3440, 1440}, {3840, 1600}, // 21:9
    {3840, 1080}, {5120, 1440}, {7680, 2160},                                             // 32:9
    {1280, 800}, {1680, 1050}, {1920, 1200}, {2560, 1600},                               // 16:10
    {640, 480}, {800, 600}, {1024, 768}, {1280, 1024}, {1600, 1200},                     // 4:3, 5:4
};
#define NSIZES (int)(sizeof k_sizes / sizeof k_sizes[0])

static pthread_mutex_t g_m = PTHREAD_MUTEX_INITIALIZER;
static WinSize g_desk = {1920, 1080};  // the display's desktop size (a guess until a display is read)
static float g_density = 1;            // its pixel density (window size = pixels / density)
static WinSize g_modes[64];            // its fullscreen modes' sizes
static int g_nmodes;
static SDL_DisplayID g_display;
static WinSize g_virtual;              // fullscreen on a size the display has no mode for (0 x 0: none)
static float g_hz;                     // its refresh rate (0: not known)
static WinDisplay g_disp[WINDISPLAY_MAX];  // the displays connected (Video > Monitor)
static SDL_DisplayID g_disp_id[WINDISPLAY_MAX];
static int g_ndisp;

static bool same(WinSize a, WinSize b) { return a.w == b.w && a.h == b.h; }

// 0 16:9, 1 21:9, 2 16:10, 3 4:3, 4 5:4, 5 32:9, 6 another shape
static int shape(int w, int h) {
    double r = h > 0 ? (double)w / h : 0;
    if (fabs(r - 16.0 / 9.0) < 0.02) return 0;
    if (r >= 2.3 && r <= 2.45) return 1;  // (64:27, 43:18 and 12:5 are all sold as 21:9)
    if (fabs(r - 1.6) < 0.02) return 2;
    if (fabs(r - 4.0 / 3.0) < 0.02) return 3;
    if (fabs(r - 1.25) < 0.02) return 4;
    if (r >= 3.5 && r <= 3.62) return 5;  // 32:9 (32:9 = 3.556)
    return 6;
}

const char *winsize_aspect(int w, int h) {
    static const char *const names[] = {"16:9", "21:9", "16:10", "4:3", "5:4", "32:9"};
    int s = shape(w, h);
    return s < 6 ? names[s] : NULL;
}

static int group(WinSize s) {  // (4:3 and 5:4 together)
    int k = shape(s.w, s.h);
    return k == 4 ? 3 : k;
}

static int cmp(const void *a, const void *b) {
    const WinSize *x = a, *y = b;
    int gx = group(*x), gy = group(*y);
    if (gx != gy) return gx - gy;
    long long ax = (long long)x->w * x->h, ay = (long long)y->w * y->h;
    return ax < ay ? -1 : ax > ay ? 1 : x->w - y->w;
}

int winsize_list(WinSize *out, bool fullscreen) {
    pthread_mutex_lock(&g_m);
    WinSize desk = g_desk, modes[64];
    int nm = g_nmodes;
    for (int i = 0; i < nm; i++) modes[i] = g_modes[i];
    pthread_mutex_unlock(&g_m);
    int n = 0;
    bool have_desk = false;
    for (int i = 0; i < NSIZES && n < WINSIZE_MAX - 1; i++) {
        WinSize s = k_sizes[i];
        bool ok = s.w <= desk.w && s.h <= desk.h;
        for (int m = 0; !ok && fullscreen && m < nm; m++) ok = same(s, modes[m]);
        if (!ok) continue;
        have_desk |= same(s, desk);
        out[n++] = s;
    }
    if (!have_desk) out[n++] = desk;
    if (g_settings.window_w >= 320 && g_settings.window_h >= 240 && g_settings.window_w <= 16384 &&
        g_settings.window_h <= 16384) {
        WinSize custom = {g_settings.window_w, g_settings.window_h};
        bool seen = false;
        for (int i = 0; i < n; i++)
            if (same(out[i], custom)) { seen = true; break; }
        if (!seen && n < WINSIZE_MAX) out[n++] = custom;
    }
    qsort(out, (size_t)n, sizeof *out, cmp);
    for (int i = 1; i < n; i++)  // (the desktop's own size first)
        if (same(out[i], desk)) {
            for (; i > 0; i--) out[i] = out[i - 1];
            out[0] = desk;
            break;
        }
    return n;
}

float winsize_refresh_rate(void) {
    pthread_mutex_lock(&g_m);
    float hz = g_hz;
    pthread_mutex_unlock(&g_m);
    return hz;
}

WinSize winsize_desktop(void) {
    pthread_mutex_lock(&g_m);
    WinSize d = g_desk;
    pthread_mutex_unlock(&g_m);
    return d;
}

static WinSize resolve(WinSize want, bool fullscreen) {
    WinSize list[WINSIZE_MAX];
    int n = winsize_list(list, fullscreen);
    if (want.w <= 0 || want.h <= 0) {
        if (fullscreen) return winsize_desktop();
        want = (WinSize){1280, 720};
    }
    for (int i = 0; i < n; i++)
        if (same(list[i], want)) return list[i];
    // not offered here (another display, or set for fullscreen only): the biggest of that shape that fits, else the
    // smallest 16:9 size, else the desktop
    int best = -1;
    for (int i = 0; i < n; i++)
        if (group(list[i]) == group(want) && list[i].w <= want.w && list[i].h <= want.h &&
            (best < 0 || list[i].w * list[i].h > list[best].w * list[best].h))
            best = i;
    if (best < 0 && !fullscreen)
        for (int i = 0; i < n; i++)
            if (group(list[i]) == 0 && (best < 0 || list[i].w * list[i].h < list[best].w * list[best].h)) best = i;
    return best >= 0 ? list[best] : winsize_desktop();
}

WinSize winsize_effective(bool fullscreen) {
    if (g_settings.window_w <= 0 || g_settings.window_h <= 0) return winsize_default(fullscreen);
    return resolve((WinSize){g_settings.window_w, g_settings.window_h}, fullscreen);
}

WinSize winsize_default(bool fullscreen) {
    WinSize s = {0, 0};
    if (!settings_handheld_size(&s.w, &s.h)) s.w = s.h = 0;  // (a handheld: its screen's own size)
    return resolve(s, fullscreen);
}

void winsize_name(WinSize s, const char *native, char *buf, int n) {
    const char *a = winsize_aspect(s.w, s.h);
    WinSize d = winsize_desktop();
    if (!native || !same(s, d)) native = NULL;
    if (a && native) snprintf(buf, (size_t)n, "%d x %d  (%s, %s)", s.w, s.h, a, native);
    else if (a || native) snprintf(buf, (size_t)n, "%d x %d  (%s)", s.w, s.h, a ? a : native);
    else snprintf(buf, (size_t)n, "%d x %d", s.w, s.h);
}

bool winsize_virtual(int *w, int *h) {
    pthread_mutex_lock(&g_m);
    WinSize v = g_virtual;
    pthread_mutex_unlock(&g_m);
    if (v.w <= 0) return false;
    *w = v.w, *h = v.h;
    return true;
}

int windisplay_list(WinDisplay *out) {
    pthread_mutex_lock(&g_m);
    int n = g_ndisp;
    for (int i = 0; i < n; i++) out[i] = g_disp[i];
    pthread_mutex_unlock(&g_m);
    return n;
}

int windisplay_current(void) {
    pthread_mutex_lock(&g_m);
    int x = 0;
    for (int i = 0; i < g_ndisp && !x; i++)
        if (g_disp_id[i] == g_display) x = i + 1;
    pthread_mutex_unlock(&g_m);
    return x;
}

// The setting's display in the list (1..; 0: Automatic or not connected): the one of its name at its place, else the
// first of its name (the displays came in another order), else (no name: a hand-edited file) the one at its place.
// g_m held.
static int target_locked(void) {
    int want = g_settings.display;
    const char *name = g_settings.display_name;
    if (want <= 0) return 0;
    if (want <= g_ndisp && (!name[0] || !strcmp(g_disp[want - 1].name, name))) return want;
    for (int i = 0; name[0] && i < g_ndisp; i++)
        if (!strcmp(g_disp[i].name, name)) return i + 1;
    return 0;
}

int windisplay_target(void) {
    pthread_mutex_lock(&g_m);
    int x = target_locked();
    pthread_mutex_unlock(&g_m);
    return x;
}

void windisplay_set(int n) {
    pthread_mutex_lock(&g_m);
    if (n >= 1 && n <= g_ndisp) {
        g_settings.display = n;
        snprintf(g_settings.display_name, sizeof g_settings.display_name, "%s", g_disp[n - 1].name);
    } else {
        g_settings.display = 0, g_settings.display_name[0] = 0;
    }
    pthread_mutex_unlock(&g_m);
}

void windisplay_name(const WinDisplay *d, int n, const char *primary, char *buf, int len) {
    if (d->primary && primary) snprintf(buf, (size_t)len, "%d: %s  (%d x %d, %s)", n, d->name, d->w, d->h, primary);
    else snprintf(buf, (size_t)len, "%d: %s  (%d x %d)", n, d->name, d->w, d->h);
}

// The displays connected (read again every half second: one plugged in or out, or its desktop size changed)
static void read_displays(void) {
    static uint64_t at;
    uint64_t now = SDL_GetTicks();
    if (at && now - at < 500) return;
    at = now;
    WinDisplay l[WINDISPLAY_MAX];
    SDL_DisplayID ids[WINDISPLAY_MAX];
    int n = 0, count = 0;
    SDL_DisplayID *ds = SDL_GetDisplays(&count), primary = SDL_GetPrimaryDisplay();
    for (int i = 0; ds && i < count && n < WINDISPLAY_MAX; i++) {
        const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(ds[i]);
        const char *name = SDL_GetDisplayName(ds[i]);
        float density = dm && dm->pixel_density > 0 ? dm->pixel_density : 1;
        WinDisplay *d = &l[n];
        memset(d, 0, sizeof *d);
        snprintf(d->name, sizeof d->name, "%s", name && *name ? name : "Display");
        d->w = dm ? (int)lroundf(dm->w * density) : 0, d->h = dm ? (int)lroundf(dm->h * density) : 0;
        d->primary = ds[i] == primary;
        ids[n++] = ds[i];
    }
    SDL_free(ds);
    pthread_mutex_lock(&g_m);
    bool same_list = n == g_ndisp;
    for (int i = 0; same_list && i < n; i++)
        same_list = ids[i] == g_disp_id[i] && !memcmp(&l[i], &g_disp[i], sizeof l[i]);
    g_ndisp = n;
    for (int i = 0; i < n; i++) g_disp[i] = l[i], g_disp_id[i] = ids[i];
    int t = target_locked();
    pthread_mutex_unlock(&g_m);
    if (same_list) return;
    for (int i = 0; i < n; i++)
        LOG("[window] display %d: %s %dx%d%s%s\n", i + 1, l[i].name, l[i].w, l[i].h, l[i].primary ? " (primary)" : "",
            t == i + 1 ? " (Video > Monitor)" : "");
    if (g_settings.display > 0 && !t)
        LOG("[window] Video > Monitor %d (%s) isn't connected: the window's own\n", g_settings.display,
            g_settings.display_name);
}

// The SDL display the setting picks (0: Automatic, or not connected)
static SDL_DisplayID target_display(void) {
    pthread_mutex_lock(&g_m);
    int t = target_locked();
    SDL_DisplayID d = t ? g_disp_id[t - 1] : 0;
    pthread_mutex_unlock(&g_m);
    return d;
}

unsigned winsize_start_display(void) { return (unsigned)target_display(); }

// The display's mode of that size with the highest refresh rate (NULL: none)
static bool find_mode(SDL_DisplayID d, WinSize s, SDL_DisplayMode *out) {
    int count = 0;
    SDL_DisplayMode **ms = SDL_GetFullscreenDisplayModes(d, &count);
    bool found = false;
    for (int i = 0; ms && i < count; i++) {
        WinSize m = {(int)lroundf(ms[i]->w * ms[i]->pixel_density), (int)lroundf(ms[i]->h * ms[i]->pixel_density)};
        if (same(m, s) && (!found || ms[i]->refresh_rate > out->refresh_rate)) *out = *ms[i], found = true;
    }
    SDL_free(ms);
    return found;
}

// Whether a mode of the desktop's size is enough faster than the desktop (165 Hz on a 60 Hz one, #623) to switch the
// display for. Not 65 Hz on a 60 Hz laptop panel: losing the focus (Windows key, Alt+Tab) switches it back, and on an
// AMD integrated GPU the whole screen froze there.
static bool faster_mode(float hz, float desktop_hz) { return hz > desktop_hz * 1.1f; }

// Read display d (its desktop size, modes, refresh rate) when it isn't the one read last (0: the primary)
static void refresh_display(SDL_DisplayID d) {
    if (!d) d = SDL_GetPrimaryDisplay();
    const SDL_DisplayMode *dm = d ? SDL_GetDesktopDisplayMode(d) : NULL;
    if (!dm) return;
    float density = dm->pixel_density > 0 ? dm->pixel_density : 1;
    WinSize desk = {(int)lroundf(dm->w * density), (int)lroundf(dm->h * density)};
    const SDL_DisplayMode *cur = SDL_GetCurrentDisplayMode(d);  // (exclusive fullscreen: the mode in use)
    float hz = cur && cur->refresh_rate > 0 ? cur->refresh_rate : dm->refresh_rate;
    SDL_DisplayMode max_mode;
    if (find_mode(d, desk, &max_mode) && faster_mode(max_mode.refresh_rate, hz)) {
        // If the monitor supports a higher refresh rate for its desktop resolution
        // (e.g. Windows 11 Dynamic Refresh Rate / power savings reporting 60 Hz while the panel is 165 Hz),
        // adopt the true panel refresh rate unless locked in exclusive fullscreen at another rate.
        if (!cur || cur == dm) hz = max_mode.refresh_rate;
    }
    settings_fps_for_display(hz);  // (Frame rate > Match display)
    pthread_mutex_lock(&g_m);
    g_hz = hz;
    bool known = d == g_display && same(desk, g_desk);
    pthread_mutex_unlock(&g_m);
    if (known) return;
    WinSize modes[64];
    int nm = 0, count = 0;
    SDL_DisplayMode **ms = SDL_GetFullscreenDisplayModes(d, &count);
    for (int i = 0; ms && i < count && nm < 64; i++) {
        WinSize s = {(int)lroundf(ms[i]->w * ms[i]->pixel_density), (int)lroundf(ms[i]->h * ms[i]->pixel_density)};
        bool dup = false;
        for (int k = 0; k < nm && !dup; k++) dup = same(modes[k], s);
        if (!dup) modes[nm++] = s;
    }
    SDL_free(ms);
    pthread_mutex_lock(&g_m);
    g_display = d, g_desk = desk, g_density = density, g_nmodes = nm;
    for (int i = 0; i < nm; i++) g_modes[i] = modes[i];
    pthread_mutex_unlock(&g_m);
    WinSize list[WINSIZE_MAX];
    char buf[512];
    int len = 0, n = winsize_list(list, true);
    for (int i = 0; i < n && len < (int)sizeof buf - 16; i++) len += snprintf(buf + len, sizeof buf - len, " %dx%d", list[i].w, list[i].h);
    LOG("[window] display %u: desktop %dx%d (density %.2f, %.2f Hz), %d fullscreen sizes; offered:%s\n", (unsigned)d,
        desk.w, desk.h, density, hz, nm, buf);
}

void winsize_refresh_start(void) {
    read_displays();
    SDL_DisplayID d = target_display();
    const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(d ? d : SDL_GetPrimaryDisplay());
    if (!dm) return;
    float density = dm->pixel_density > 0 ? dm->pixel_density : 1;
    pthread_mutex_lock(&g_m);  // (g_display stays: the modes are still to be read)
    g_desk = (WinSize){(int)lroundf(dm->w * density), (int)lroundf(dm->h * density)}, g_density = density;
    pthread_mutex_unlock(&g_m);
}

void winsize_refresh(void *win) {
    read_displays();
    // (no window yet: the display it will be made on)
    refresh_display(win ? SDL_GetDisplayForWindow((SDL_Window *)win) : target_display());
}

// Savage Wind Configuration (runtime/ui/launcher.mm) is always a window, never fullscreen: the size the player left it
// at (#1933; at most the display's usable area), or 1280 x 800 points, at most 90 % of that area; never smaller than
// 960 x 600 (or the display). It opens maximized if it was closed so. The game's own Video settings
// (fullscreen, size, monitor) apply once Play is pressed (winsize_config_mode(false), then winsize_apply).
static bool g_config_mode;
static SDL_Window *g_config_sized;  // the window that has Configuration's size (sized once: the player's own resizing stays)
static WinSize g_config_seen;        // its size then, or as noted since
void winsize_config_mode(bool on) { g_config_mode = on; }
bool winsize_config_active(void) { return g_config_mode; }
void winsize_config_size(unsigned display, int *w, int *h, int *min_w, int *min_h) {
    int cw = 1280, ch = 800, mw = 960, mh = 600;
    bool own = g_settings.config_w > 0 && g_settings.config_h > 0;
    if (own) cw = g_settings.config_w, ch = g_settings.config_h;
    SDL_Rect u;
    if (display && SDL_GetDisplayUsableBounds((SDL_DisplayID)display, &u) && u.w > 0 && u.h > 0) {
        int most_w = own ? u.w : u.w * 9 / 10, most_h = own ? u.h : u.h * 9 / 10;
        if (cw > most_w) cw = most_w;
        if (ch > most_h) ch = most_h;
        if (mw > u.w) mw = u.w;
        if (mh > u.h) mh = u.h;
    }
    if (cw < mw) cw = mw;
    if (ch < mh) ch = mh;
    *w = cw, *h = ch;
    if (min_w) *min_w = mw;
    if (min_h) *min_h = mh;
}

static void config_window(SDL_Window *w) {
    SDL_DisplayID d = SDL_GetDisplayForWindow(w);
    if (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN) {
        SDL_SetWindowFullscreen(w, false);
        SDL_SyncWindow(w);
    }
    if (g_config_sized != w && (SDL_GetWindowFlags(w) & SDL_WINDOW_MAXIMIZED)) SDL_RestoreWindow(w), SDL_SyncWindow(w);
    int cw, ch, mw, mh;
    winsize_config_size(d, &cw, &ch, &mw, &mh);
    SDL_SetWindowMinimumSize(w, mw, mh);
    int now_w = 0, now_h = 0;
    SDL_GetWindowSize(w, &now_w, &now_h);
    if (g_config_sized != w || now_w < mw || now_h < mh) {
        // the whole window on the screen, title bar too, when the size kept is nearly the display's
        int top = 0, left = 0, bottom = 0, right = 0;
        SDL_Rect u;
        if (d && SDL_GetDisplayUsableBounds(d, &u) && SDL_GetWindowBordersSize(w, &top, &left, &bottom, &right)) {
            if (cw > u.w - left - right && u.w - left - right >= mw) cw = u.w - left - right;
            if (ch > u.h - top - bottom && u.h - top - bottom >= mh) ch = u.h - top - bottom;
        }
        SDL_SetWindowSize(w, cw, ch);
        if (d) SDL_SetWindowPosition(w, (int)SDL_WINDOWPOS_CENTERED_DISPLAY(d), (int)SDL_WINDOWPOS_CENTERED_DISPLAY(d));
        SDL_SyncWindow(w);
        SDL_GetWindowSize(w, &g_config_seen.w, &g_config_seen.h);
        if (g_settings.config_max) SDL_MaximizeWindow(w);
        g_config_sized = w;
        LOG("[window] Configuration: a %dx%d window (at least %dx%d)%s\n", cw, ch, mw, mh, g_settings.config_max ? ", maximized" : "");
    }
}

bool winsize_config_note(void *win, bool now) {
    SDL_Window *w = (SDL_Window *)win;
    static WinSize last;
    static bool last_max, known;
    static uint64_t since;
    if (!w || !g_config_mode || g_config_sized != w || getenv("SAVAGEWIND_WINDOW") || getenv("SAVAGEWIND_HIDDEN")) return false;
    SDL_WindowFlags f = SDL_GetWindowFlags(w);
    if (f & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIDDEN)) return false;
    bool max = (f & SDL_WINDOW_MAXIMIZED) != 0;
    WinSize s = {0, 0};
    SDL_GetWindowSize(w, &s.w, &s.h);
    uint64_t t = SDL_GetTicks();
    if (!same(s, last) || max != last_max || !known) last = s, last_max = max, since = t, known = true;
    if (!now && t - since < 1000) return false;  // (still being dragged)
    bool changed = max != g_settings.config_max;
    g_settings.config_max = max;
    if (!max && s.w > 0 && s.h > 0 && !same(s, g_config_seen)) {  // (maximized: the size to go back to stays)
        g_config_seen = s;
        g_settings.config_w = s.w, g_settings.config_h = s.h;
        changed = true;
    }
    return changed;
}

void winsize_apply(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    if (!w) return;
    if (g_config_mode && !getenv("SAVAGEWIND_WINDOW")) {  // (Configuration: its own window; test windows keep theirs)
        config_window(w);
        return;
    }
    if (g_config_sized == w) {  // (back from Configuration: the game's sizes, from a plain window as always)
        g_config_sized = NULL;
        if (SDL_GetWindowFlags(w) & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(w), SDL_SyncWindow(w);
    }
    SDL_SetWindowMinimumSize(w, 0, 0);
    static bool first = true;
    // test windows (SAVAGEWIND_WINDOW / SAVAGEWIND_HIDDEN) keep their size and display at start and are never made
    // fullscreen
    bool test = getenv("SAVAGEWIND_WINDOW") || getenv("SAVAGEWIND_HIDDEN");
    bool keep_size = first && getenv("SAVAGEWIND_WINDOW");
    first = false;
    read_displays();
    bool fs = g_settings.fullscreen && !test;
    // Steam's Gaming Mode on a handheld: gamescope's game display can be another shape than the screen (1920x1080 on a
    // Deck's 1280x800: bars), and fullscreen takes that size. A plain window of the size set fills the screen instead.
    const char *cd = getenv("XDG_CURRENT_DESKTOP");
    int hw, hh;
    if (fs && settings_handheld_size(&hw, &hh) && (getenv("GAMESCOPE_WAYLAND_DISPLAY") || (cd && !strcmp(cd, "gamescope")))) {
        fs = false;
        static bool logged;
        if (!logged) LOG("[window] gamescope: a window, not fullscreen\n"), logged = true;
    }
    // Video > Monitor: to that display first (out of fullscreen for the move: a fullscreen window keeps its display)
    SDL_DisplayID to = test ? 0 : target_display(), d = SDL_GetDisplayForWindow(w);
    if (to && to != d) {
        if (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN) {
            SDL_SetWindowFullscreen(w, false);
            SDL_SyncWindow(w);
        }
        if (SDL_GetWindowFlags(w) & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(w);
        SDL_SetWindowPosition(w, (int)SDL_WINDOWPOS_CENTERED_DISPLAY(to), (int)SDL_WINDOWPOS_CENTERED_DISPLAY(to));
        SDL_SyncWindow(w);
        d = SDL_GetDisplayForWindow(w);
        LOG("[window] to display %u (Video > Monitor)%s\n", (unsigned)to, d == to ? "" : ": it stayed where it was");
    }
    refresh_display(d);
    WinSize s = winsize_effective(fs), desk = winsize_desktop(), virt = {0, 0};
    if (fs) {
        // Video > Fullscreen mode: a display mode for a size other than the desktop's (Automatic), for every size
        // (Exclusive), or for none (Borderless: another size is the image scaled to the screen)
        int fm = g_settings.fullscreen_mode;
        SDL_DisplayMode mode;
        bool has_mode = find_mode(d, s, &mode);
        const SDL_DisplayMode *dm = d ? SDL_GetDesktopDisplayMode(d) : NULL;
        bool higher_hz = has_mode && dm && faster_mode(mode.refresh_rate, dm->refresh_rate);
        bool want_mode = fm == FSMODE_EXCLUSIVE || (fm != FSMODE_BORDERLESS && (!same(s, desk) || higher_hz));
        bool exclusive = want_mode && has_mode;
        if (!same(s, desk) && !exclusive) virt = s;
        SDL_SetWindowFullscreenMode(w, exclusive ? &mode : NULL);  // (NULL: borderless, the desktop's size)
        SDL_SetWindowFullscreen(w, true);
        if (exclusive) {
            float mode_hz = mode.refresh_rate > 0 ? mode.refresh_rate : winsize_refresh_rate();
            pthread_mutex_lock(&g_m);
            g_hz = mode_hz;
            pthread_mutex_unlock(&g_m);
            settings_fps_for_display(mode_hz);
            LOG("[window] fullscreen %dx%d (display mode, %.2f Hz)\n", s.w, s.h, mode.refresh_rate);
        } else {
            LOG("[window] fullscreen %dx%d (%s)\n", s.w, s.h, virt.w ? "borderless, image scaled to the screen" : "borderless");
        }
    } else {
        SDL_SetWindowFullscreen(w, false);
        if (!keep_size) {
            if (SDL_GetWindowFlags(w) & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(w);
            pthread_mutex_lock(&g_m);
            float density = g_density;
            pthread_mutex_unlock(&g_m);
            SDL_SetWindowSize(w, (int)lroundf(s.w / density), (int)lroundf(s.h / density));
            // centred in the usable area (not under the taskbar); the title bar stays on screen when it doesn't fit
            SDL_Rect u;
            if (d && SDL_GetDisplayUsableBounds(d, &u)) {
                int top = 0, x = u.x + (u.w - (int)lroundf(s.w / density)) / 2,
                    y = u.y + (u.h - (int)lroundf(s.h / density)) / 2;
                SDL_GetWindowBordersSize(w, &top, NULL, NULL, NULL);
                if (y < u.y + top) y = u.y + top;
                if (x < u.x) x = u.x;
                SDL_SetWindowPosition(w, x, y);
            }
            LOG("[window] window %dx%d\n", s.w, s.h);
        }
    }
    pthread_mutex_lock(&g_m);
    g_virtual = virt;
    pthread_mutex_unlock(&g_m);
}
