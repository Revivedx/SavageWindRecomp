#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "settings.h"
#include "window_size.h"

Settings g_settings;
bool settings_handheld_size(int *w, int *h) { (void)w; (void)h; return false; }
void settings_fps_for_display(float hz) { (void)hz; }
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

int main(void) {
    const char *aspect = winsize_aspect(1600, 900);
    assert(aspect != NULL);
    assert(!strcmp(aspect, "16:9"));

    char name[64];
    winsize_name((WinSize){1600, 900}, NULL, name, sizeof name);
    assert(!strcmp(name, "1600 x 900  (16:9)"));

    WinSize list[WINSIZE_MAX];
    int n = winsize_list(list, false);
    assert(n > 0);

    bool found = false;
    for (int i = 0; i < n; i++) {
        if (list[i].w == 1600 && list[i].h == 900) {
            found = true;
            break;
        }
    }
    assert(found);

    const char *aspect329 = winsize_aspect(5120, 1440);
    assert(aspect329 != NULL);
    assert(!strcmp(aspect329, "32:9"));

    g_settings.window_w = 7680;
    g_settings.window_h = 1440;
    WinSize custom = winsize_effective(false);
    assert(custom.w == 7680 && custom.h == 1440);
    n = winsize_list(list, false);
    bool custom_found = false;
    for (int i = 0; i < n; i++) {
        if (list[i].w == 7680 && list[i].h == 1440) {
            custom_found = true;
            break;
        }
    }
    assert(custom_found);

    // Savage Wind Configuration's window (#1933): the player's size and maximized state are kept, the game's own
    // window size is left alone, and a size bigger than the display is cut to it
    int w, h, mw, mh;
    winsize_config_size(0, &w, &h, &mw, &mh);
    assert(w == 1280 && h == 800 && mw == 960 && mh == 600);
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    assert(SDL_Init(SDL_INIT_VIDEO));
    g_settings.window_w = 1280, g_settings.window_h = 720;
    winsize_refresh(NULL);
    SDL_Window *win = SDL_CreateWindow("test", 640, 480, SDL_WINDOW_RESIZABLE);
    assert(win);
    winsize_config_mode(true);
    winsize_apply(win);
    assert(!winsize_config_note(win, true));  // (not touched: nothing to keep)
    assert(!g_settings.config_w && !g_settings.config_max);
    SDL_SetWindowSize(win, 1000, 700);
    SDL_SyncWindow(win);
    assert(!winsize_config_note(win, false));  // (still moving)
    assert(winsize_config_note(win, true));
    assert(g_settings.config_w == 1000 && g_settings.config_h == 700);
    assert(!winsize_config_note(win, true));
    winsize_config_mode(false);
    winsize_apply(win);  // Play
    SDL_GetWindowSize(win, &w, &h);
    WinSize game = winsize_effective(false);
    assert(w == game.w && h == game.h && g_settings.window_w == 1280 && g_settings.window_h == 720);
    assert(!winsize_config_note(win, true));
    winsize_config_mode(true);
    winsize_apply(win);  // back from the game
    SDL_GetWindowSize(win, &w, &h);
    assert(w == 1000 && h == 700);
    g_settings.config_w = g_settings.config_h = 16000;
    winsize_config_size(SDL_GetDisplayForWindow(win), &w, &h, NULL, NULL);
    SDL_Rect u;
    assert(SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(win), &u) && w == u.w && h == u.h);
    SDL_DestroyWindow(win);
    SDL_Quit();

    printf("test_window_size: ok\n");
    return 0;
}
