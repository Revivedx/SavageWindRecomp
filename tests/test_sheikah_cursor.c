#include <SDL3/SDL.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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

    // Multi-DPI .cur export produces valid Windows cursor file headers and pixels.
    const char *cur_path = "build/test_sheikah.cur";
    assert(sheikah_cursor_save_cur(cur_path));
    FILE *cf = fopen(cur_path, "rb");
    assert(cf != NULL);
    uint8_t cur[64];
    size_t nr = fread(cur, 1, sizeof cur, cf);
    assert(nr >= 6 + 16 * 3);
    uint16_t reserved = (uint16_t)(cur[0] | (cur[1] << 8));
    uint16_t type = (uint16_t)(cur[2] | (cur[3] << 8));
    uint16_t count = (uint16_t)(cur[4] | (cur[5] << 8));
    assert(reserved == 0 && type == 2 && count == 3);
    int hot1 = 0;
    SDL_Surface *s1 = sheikah_cursor_surface(1.0f, &hot1);
    assert(s1 != NULL && cur[6] == (uint8_t)s1->w && cur[7] == (uint8_t)s1->h);
    uint16_t hx = (uint16_t)(cur[10] | (cur[11] << 8)), hy = (uint16_t)(cur[12] | (cur[13] << 8));
    uint32_t img_off = (uint32_t)(cur[18] | (cur[19] << 8) | (cur[20] << 16) | (cur[21] << 24));
    assert(hx == (uint16_t)hot1 && hy == (uint16_t)hot1 && img_off == 6 + 16 * 3);
    uint8_t bih[40];
    assert(fseek(cf, (long)img_off, SEEK_SET) == 0 && fread(bih, 1, sizeof bih, cf) == sizeof bih);
    uint32_t bisize = (uint32_t)(bih[0] | (bih[1] << 8) | (bih[2] << 16) | (bih[3] << 24));
    uint32_t bih_h = (uint32_t)(bih[8] | (bih[9] << 8) | (bih[10] << 16) | (bih[11] << 24));
    uint16_t bpp = (uint16_t)(bih[14] | (bih[15] << 8));
    assert(bisize == 40 && bih_h == (uint32_t)(s1->h * 2) && bpp == 32);
    int opaque = 0;
    for (int i = 0; i < s1->w * s1->h; i++) {
        uint8_t px[4];
        assert(fread(px, 1, 4, cf) == 4);
        if (px[3] > 0) opaque++;
    }
    assert(opaque > 0);
    fclose(cf);
    remove(cur_path);
    SDL_DestroySurface(s1);

    printf("PASS: sheikah_cursor_use honours custom_cursor toggle\n");
    return 0;
}
