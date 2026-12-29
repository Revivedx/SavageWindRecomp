// Window size (Video > Window size, runtime/window_size.c): the sizes offered, the window and fullscreen mode they
// give, and the image size in fullscreen when the display has no mode of that size.
#pragma once
#include <stdbool.h>

typedef struct { int w, h; } WinSize;
enum { WINSIZE_MAX = 48 };

// The sizes offered: the desktop's own size first, then the others grouped by shape (16:9, 21:9, 16:10, 4:3 / 5:4,
// then any other the desktop has): those of the list that fit on the window's display. Fullscreen also offers bigger
// sizes the display has a mode for (GPU downsampling such as NVIDIA DSR). Any thread.
int winsize_list(WinSize *out, bool fullscreen);
// The size the setting gives (g_settings.window_w / window_h; unset: 1280 x 720 in a window, the desktop in
// fullscreen), one of the sizes offered. Any thread.
WinSize winsize_effective(bool fullscreen);
WinSize winsize_default(bool fullscreen);  // (the setting unset)
WinSize winsize_desktop(void);
// The window's display's refresh rate, Hz (0: not known yet). Any thread.
float winsize_refresh_rate(void);
// "1920 x 1080  (16:9)"; the desktop's size with `native` (the word, translated; NULL: none) too:
// "1920 x 1080  (16:9, native)"
void winsize_name(WinSize s, const char *native, char *buf, int n);
// "16:9", "21:9", "16:10", "4:3", "5:4", or NULL for another shape
const char *winsize_aspect(int w, int h);
// Fullscreen on a size the display has no mode for: the game image is that size, scaled to fit the screen (true, and
// the size). Any thread.
bool winsize_virtual(int *w, int *h);

// Video > Monitor: the displays connected, in SDL's order (the setting's display n is the list's n - 1). Any thread.
enum { WINDISPLAY_MAX = 8 };
typedef struct { char name[64]; int w, h; bool primary; } WinDisplay;
int windisplay_list(WinDisplay *out);
int windisplay_current(void);  // the window's display: its number in the list (1..; 0: not known)
int windisplay_target(void);   // the display the setting picks (1..; 0: Automatic, or that display isn't connected)
void windisplay_set(int n);    // the setting: 0 Automatic, n the list's n-th display (by its name too)
// "2: DELL U2723QE  (3840 x 2160, primary)"
void windisplay_name(const WinDisplay *d, int n, const char *primary, char *buf, int len);

// Main thread (the window loop): read the window's display again when it changed; apply the setting to the window
// (and move it to the display the setting picks). winsize_start_display: the display to make the window on (an
// SDL_DisplayID; 0 the primary), after winsize_refresh_start.
// winsize_refresh_start: before the window is made, only the displays there are and the desktop size of the window's. Its
// modes can take a quarter of a second, and SDL reads them again once there is a window: winsize_apply reads them for the
// game, and Configuration after its first pictures (#1933).
void winsize_refresh_start(void);
void winsize_refresh(void *sdl_window);
void winsize_apply(void *sdl_window);
unsigned winsize_start_display(void);

// Savage Wind Configuration's window (runtime/ui/launcher.mm): while on, winsize_apply makes the window a window of
// Configuration's size, never fullscreen, whatever Video says; off (Play), the next winsize_apply puts the game's back.
// Its size and whether it is maximized are the player's from the last time (g_settings.config_w, config_h, config_max).
// winsize_config_size: that size in points on a display (0: no display known), and the smallest it may be resized to.
void winsize_config_mode(bool on);
bool winsize_config_active(void);
void winsize_config_size(unsigned display, int *w, int *h, int *min_w, int *min_h);
// Once per frame of Configuration: puts the size the player gave the window into g_settings once it has been still for
// a second (now: at once, as it closes). True: g_settings changed, to be saved.
bool winsize_config_note(void *sdl_window, bool now);
