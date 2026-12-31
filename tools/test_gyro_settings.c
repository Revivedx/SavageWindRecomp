// Run twice with the same temporary file to verify persistence across separate boots.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../runtime/settings.c"
#include "../runtime/looks.c"
#include "../runtime/hle/bindings.c"
#include "../runtime/light_colour.c"
GameSites g_site;  // (no game: bindings.c finds no HUD prompt)

const TextLanguage g_text_languages[] = {{"Auto", NULL, NULL}};
const VoiceLanguage g_voice_languages[] = {{"Auto", NULL}};
const int g_ntext_languages = 1, g_nvoice_languages = 1;
int input_pad_family(void) { return 0; }
bool fsr3_upscaler_enabled(void) { return false; }
float winsize_refresh_rate(void) { return 0; }
bool framepace_dialogue_ui(void) { return false; }  // (act_poll's conversation check)
bool input_cam_live(void) { return false; }
bool input_pad_id_sensor_only(SDL_JoystickID id) { (void)id; return false; }
bool input_toggle_sprint_action(bool held) { return held; }
bool rtr_supported(void) { return false; }  // (settings.c: the ray-traced graphics presets are offered with it)
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

int main(int argc, char **argv) {
    assert(argc == 4 || argc == 5);
    setenv("SAVAGEWIND_SETTINGS", argv[1], 1);
    settings_load();
    assert(g_settings.pc_gyro == (atoi(argv[2]) != 0));
    assert(g_settings.gyro_scene == (atoi(argv[3]) != 0));
    if(argc>4)assert(g_bind_key[BIND_GYRO_UP]==SDL_SCANCODE_H);
    // UI changes must remain possible even when startup debug overrides were supplied.
    g_settings.pc_gyro = !g_settings.pc_gyro;
    g_settings.gyro_scene = !g_settings.gyro_scene;
    g_bind_key[BIND_GYRO_UP]=SDL_SCANCODE_H;
    settings_save();
    printf("PASS: load keyboard=%s drag=%s, toggle and save for next boot\n", argv[2], argv[3]);
}
