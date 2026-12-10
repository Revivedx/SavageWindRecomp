#include <SDL3/SDL.h>
#include <assert.h>
#include <stdio.h>

#include "settings.h"
#include "sheikah_cursor.h"

Settings g_settings = {.custom_cursor = false};

int main(void) {
    assert(SDL_Init(SDL_INIT_VIDEO));
    SDL_Window *w = SDL_CreateWindow("test_sheikah_cursor", 64, 64, SDL_WINDOW_HIDDEN);
    assert(w != NULL);

    SDL_Cursor *def = SDL_GetDefaultCursor();
    assert(def != NULL);
    assert(SDL_GetCursor() == def);

    // Off initially: never allocates or overrides the system cursor.
    sheikah_cursor_use(w);
    assert(SDL_GetCursor() == def);

    // Turning on switches to the Sheikah cursor.
    g_settings.custom_cursor = true;
    sheikah_cursor_use(w);
    SDL_Cursor *custom = sheikah_cursor(w);
    assert(custom != NULL && custom != def);
    assert(SDL_GetCursor() == custom);

    // Turning off restores the system default cursor.
    g_settings.custom_cursor = false;
    sheikah_cursor_use(w);
    assert(SDL_GetCursor() == def);

    // While off, another active system cursor (e.g. I-beam) is left untouched.
    SDL_Cursor *ibeam = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_TEXT);
    assert(ibeam != NULL);
    assert(SDL_SetCursor(ibeam));
    sheikah_cursor_use(w);
    assert(SDL_GetCursor() == ibeam);

    // Turning back on restores the Sheikah cursor.
    g_settings.custom_cursor = true;
    sheikah_cursor_use(w);
    assert(SDL_GetCursor() == custom);

    SDL_SetCursor(def);
    SDL_DestroyCursor(ibeam);
    SDL_DestroyWindow(w);
    SDL_Quit();
    printf("PASS: sheikah_cursor_use honours custom_cursor toggle\n");
    return 0;
}
