// Photo mode extras for the free camera (hle/freecam.c), only while it is on: a colour filter, the hour of the day,
// and a picture saved to screenshots/. Keys: F8 next filter, [ and ] an hour back and on, F7 a picture; on a
// controller the d-pad: up filter, left / right hour, down picture (the free camera has the controller then, so the
// game sees none of these). Turning the free camera off puts the hour back and drops the filter: the photo's look is
// not left on the game.
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "../hle.h"
#include "../platform.h"
#include "../settings.h"

// Over Video > Colour's own settings, which stay as they are (runtime/color_grade.c color_grade_get)
static const struct { const char *name; int saturation, contrast, temperature, exposure; } filters[] = {
    {"none", 0, 0, 0, 0},      {"black and white", -100, 15, 0, 0}, {"faded", -50, 15, 85, -3},
    {"vivid", 45, 15, 0, 0},   {"golden", 0, 10, 55, -3},           {"cold", -10, 5, -60, 0},
};
#define FILTERS ((int)(sizeof filters / sizeof filters[0]))
static atomic_int filter;

// Requests from the input thread, taken up on the game's own (photo_frame): the clock lives in guest memory
static atomic_int hour_steps, hour_reset;
static float hour_before = -1;  // the hour when the free camera came on and the photo first changed it

float test_warp_hour(bool *held);       // runtime/services/test_warp.c (the control socket's `hour`)
void test_warp_set_hour(float hour);
bool freecam_active(void);

bool photo_filter_get(int *saturation, int *contrast, int *temperature, int *exposure) {
    int f = filter;
    if (!f || !freecam_active()) return false;
    *saturation = filters[f].saturation, *contrast = filters[f].contrast;
    *temperature = filters[f].temperature, *exposure = filters[f].exposure;
    return true;
}

static void filter_next(void) {
    filter = (filter + 1) % FILTERS;
    LOG("[photo] filter: %s\n", filters[filter].name);
}

static atomic_bool shot_pending;  // (the next saved picture is the photo mode's: device.c calls photo_saved)
static char saved_path[256];
static atomic_int saved_seq;

// (vulkan/device.c, the presenter) the picture asked for has been written to path
void photo_saved(const char *path) {
    if (!atomic_exchange(&shot_pending, false)) return;
    snprintf(saved_path, sizeof saved_path, "%s", path);
    atomic_fetch_add(&saved_seq, 1);
}

// (ui/menu.mm) a number that changes with each picture saved, and its path
int photo_saved_seq(const char **path) {
    *path = saved_path;
    return atomic_load(&saved_seq);
}

static void shot(void) {
    extern char g_window_shot_request[256];  // (hle/input.c: the presenter saves the next frame there)
    char when[32] = "0";
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    if (tm) strftime(when, sizeof when, "%Y%m%d-%H%M%S", tm);
    SDL_CreateDirectory("screenshots");  // (in the data folder: the working directory, runtime/paths.h)
    static int same_second;
    static char last[32];
    same_second = strcmp(last, when) ? 0 : same_second + 1;
    snprintf(last, sizeof last, "%s", when);
    if (same_second) snprintf(g_window_shot_request, sizeof g_window_shot_request, "screenshots/savagewind-%s-%d.png", when, same_second);
    else snprintf(g_window_shot_request, sizeof g_window_shot_request, "screenshots/savagewind-%s.png", when);
    atomic_store(&shot_pending, true);
    LOG("[photo] picture: %s\n", g_window_shot_request);
}

// (freecam.c) on or off
void photo_reset(bool on) {
    filter = 0;
    hour_steps = 0;
    if (!on) hour_reset = 1;
}

// Request a screenshot to be saved by the presenter on the next frame
void photo_take(void) {
    shot();
}

// Export a full-resolution PNG alongside Camera Rune album JPEGs without triggering photo-mode toasts: the picture the
// renderer kept at the shutter (nvn/vulkan/exec.c album_before_draw), once the game has written its own to the album. The
// screen itself shows "Save this picture?" by then.
static char album_path[256];
static atomic_bool album_asked;

// (the presenter, once a frame) the picture to write now, or NULL
const char *photo_album_pending(void) {
    return atomic_load_explicit(&album_asked, memory_order_acquire) ? album_path : NULL;
}

void photo_album_written(bool ok) {
    if (ok) LOG("[photo] album export: %s\n", album_path);
    atomic_store_explicit(&album_asked, false, memory_order_release);
}

void photo_album_export(const char *save_path) {
    if (!g_settings.album_hq_export || !save_path || atomic_load(&album_asked)) return;
    if (!strstr(save_path, "/album/") && !strstr(save_path, "\\album\\")) return;
    const char *s1 = strrchr(save_path, '/'), *s2 = strrchr(save_path, '\\');
    const char *base = s1 > s2 ? s1 + 1 : s2 ? s2 + 1 : save_path;
    size_t len = strlen(base);
    if (strncmp(base, "pict_", 5) != 0 || len < 9 || strcmp(base + len - 4, ".jpg") != 0) return;
    size_t stem_len = len - 4;
    if (stem_len > 120) stem_len = 120;
    char stem[128];
    memcpy(stem, base, stem_len);
    stem[stem_len] = 0;

    SDL_CreateDirectory("screenshots");
    SDL_CreateDirectory("screenshots/album");
    char out[256];
    snprintf(out, sizeof out, "screenshots/album/%s.png", stem);
    struct stat st;
    if (stat(out, &st) == 0) {
        char when[32] = "0";
        time_t t = time(NULL);
        struct tm *tm = localtime(&t);
        if (tm) strftime(when, sizeof when, "%Y%m%d-%H%M%S", tm);
        snprintf(out, sizeof out, "screenshots/album/%s-%s.png", stem, when);
    }
    snprintf(album_path, sizeof album_path, "%s", out);
    atomic_store_explicit(&album_asked, true, memory_order_release);
}

// (hle/input.c) keys while the free camera is on; true: taken
bool photo_key(int scancode) {
    switch (scancode) {
    case SDL_SCANCODE_F8: filter_next(); return true;
    case SDL_SCANCODE_F7: shot(); return true;
    case SDL_SCANCODE_LEFTBRACKET: hour_steps--; return true;
    case SDL_SCANCODE_RIGHTBRACKET: hour_steps++; return true;
    }
    return false;
}

// (hle/input.c) the controller's buttons while the free camera is on (SDL_GamepadButton bits): new presses only
void photo_pad(uint32_t buttons) {
    static uint32_t was;
    uint32_t down = buttons & ~was;
    was = buttons;
    if (down >> SDL_GAMEPAD_BUTTON_DPAD_UP & 1) filter_next();
    if (down >> SDL_GAMEPAD_BUTTON_DPAD_DOWN & 1) shot();
    if (down >> SDL_GAMEPAD_BUTTON_DPAD_LEFT & 1) hour_steps--;
    if (down >> SDL_GAMEPAD_BUTTON_DPAD_RIGHT & 1) hour_steps++;
}

// (freecam.c freecam_frame, each frame on the game's thread) the hour changes asked for
void photo_frame(void) {
    if (hour_reset) {
        hour_reset = 0;
        if (hour_before >= 0) test_warp_set_hour(hour_before);
        hour_before = -1;
    }
    int steps = atomic_exchange(&hour_steps, 0);
    if (!steps || !freecam_active()) return;
    float now = test_warp_hour(NULL);
    if (now < 0) return;  // (no world yet)
    if (hour_before < 0) hour_before = now;
    float h = (float)((int)now + steps);
    while (h < 0) h += 24;
    while (h >= 24) h -= 24;
    test_warp_set_hour(h);
    LOG("[photo] hour %.1f -> %.0f\n", now, h);
}
