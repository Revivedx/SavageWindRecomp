#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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

    printf("test_window_size: ok\n");
    return 0;
}
