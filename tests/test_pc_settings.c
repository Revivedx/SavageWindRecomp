// Run twice with the same temporary file to verify persistence across separate boots.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../runtime/settings.c"
#include "../runtime/looks.c"
#include "../runtime/hle/bindings.c"
#include "../runtime/light_colour.c"
bool input_pad_id_sensor_only(SDL_JoystickID id) { (void)id; return false; }  // (runtime/hle/input.c)
bool input_toggle_sprint_action(bool held) { return held; }  // (runtime/hle/input.c)
GameSites g_site;  // (no game: bindings.c finds no HUD prompt)

const TextLanguage g_text_languages[] = {{"Auto", NULL, NULL}};
const VoiceLanguage g_voice_languages[] = {{"Auto", NULL}};
const int g_ntext_languages = 1, g_nvoice_languages = 1;
int input_pad_family(void) { return 0; }
bool fsr3_upscaler_enabled(void) { return false; }
float winsize_refresh_rate(void) { return 0; }
bool framepace_dialogue_ui(void) { return false; }
bool input_cam_live(void) { return false; }
static bool g_rt_card = true;
bool rtr_supported(void) { return g_rt_card; }  // (settings.c: the ray-traced presets are offered with it)
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

int main(int argc, char **argv) {
    assert(argc == 6);
    setenv("SAVAGEWIND_SETTINGS", argv[1], 1);
    if (!strcmp(argv[2], "legacy")) {  // Disable keyboard in play (until 0.7.3) is Input source's Controller and mouse
        settings_load();
        assert(g_settings.input_source == atoi(argv[3]));
        settings_save();
        return 0;
    }
    settings_load();
    assert(g_settings.dualsense_speaker_main == DS_SPEAKER_MAIN_MODE);  // (not in the file: as the speaker's mode has it)
    assert(g_settings.pc_cursor == (atoi(argv[2]) != 0));
    assert(g_settings.rumble == (atoi(argv[3]) != 0));
    assert(g_settings.guide_menu_button == (atoi(argv[3]) != 0));
    assert(g_settings.input_source == (atoi(argv[4]) % INPUT_SOURCE_COUNT));
    assert(g_settings.sparse_heap == atoi(argv[4]));
    assert(g_settings.tex_lod_bias == atoi(argv[5]));
    assert(g_settings.audio_output == atoi(argv[4]));
    assert(g_settings.rstick_rotation == atoi(argv[4]) % RSTICK_ROT_COUNT);
    assert(g_settings.hud_hide_hearts == (atoi(argv[3]) == 0));
    assert(g_settings.hud_hide_minimap == (atoi(argv[3]) == 0));
    assert(g_settings.health_regen == (atoi(argv[3]) == 0));
    assert(g_settings.show_health == (atoi(argv[3]) == 0));
    assert(g_settings.text_size == (atoi(argv[3]) == 0 ? 130 : 100));
    assert(g_settings.tone_mapper == (atoi(argv[3]) != 0));
    assert(g_settings.transparent_gfx_menu == (atoi(argv[3]) == 0));
    assert(g_settings.menu_xbox_ab == (atoi(argv[3]) == 0));
    assert(g_settings.quick_replace_chests == (atoi(argv[3]) == 0));
    assert(!g_settings.quick_replace_ground);
    assert(g_settings.collectibles_map_koroks == (atoi(argv[3]) == 0));
    assert(!g_settings.collectibles_map_shrines);
    assert(g_settings.custom_cursor == (atoi(argv[3]) != 0));
    assert(g_settings.achievements == (atoi(argv[3]) == 0));  // (off by default since settings version 6, flipped below)
    assert(fabsf(g_settings.stick_deadzone[0] - (atoi(argv[3]) != 0 ? STICK_DEADZONE_DEFAULT : 0.25f)) < 0.005f);
    assert(fabsf(g_settings.stick_deadzone[1] - (atoi(argv[3]) != 0 ? STICK_DEADZONE_DEFAULT : 0.18f)) < 0.005f);
    assert(g_settings.ach_popup_style == (atoi(argv[3]) == 0 ? ACH_POPUP_STEAM : ACH_POPUP_CLASSIC));
    assert(g_settings.ach_progress_popups == (atoi(argv[3]) == 0));
    assert(g_settings.manual_reward_claim == (atoi(argv[3]) == 0));
    assert(g_settings.contact_shadows == (atoi(argv[3]) == 0 ? 50 : 0));  // (off by default, flipped below)
    // The 40 FPS desktop limit in the fixture must survive each save and reload.
    assert(!g_settings.fps_display && g_settings.fps_limit == 40);
    // Video > Frame rate: 40 between 30 and 60, then 72 (#1080) and 80 (#1312).
    {
        const int *fps;
        int n = fps_choices(&fps), at60 = -1, at72 = -1, at80 = -1, at90 = -1;
        for (int i = 0; i < n; i++) {
            assert(i == 0 || fps[i] > fps[i - 1]);
            if (fps[i] == 60) at60 = i;
            if (fps[i] == 72) at72 = i;
            if (fps[i] == 80) at80 = i;
            if (fps[i] == 90) at90 = i;
        }
        assert(at60 >= 2 && fps[at60 - 2] == 30 && fps[at60 - 1] == 40);
        assert(at72 == at60 + 1 && at80 == at72 + 1 && at90 == at80 + 1);
    }
    g_settings.rumble = !g_settings.rumble;
    g_settings.guide_menu_button = !g_settings.guide_menu_button;
    g_settings.input_source = (g_settings.input_source + 1) % INPUT_SOURCE_COUNT;
    // UI changes must remain possible even when startup debug overrides were supplied.
    g_settings.pc_cursor = !g_settings.pc_cursor;
    g_settings.sparse_heap = (g_settings.sparse_heap + 1) % SPARSE_HEAP_COUNT;
    g_settings.tex_lod_bias = (g_settings.tex_lod_bias + 1) % TEX_LOD_COUNT;
    g_settings.audio_output = (g_settings.audio_output + 1) % AUDIO_OUT_COUNT;
    g_settings.rstick_rotation = (g_settings.rstick_rotation + 1) % RSTICK_ROT_COUNT;
    g_settings.hud_hide_hearts = !g_settings.hud_hide_hearts;
    g_settings.hud_hide_minimap = !g_settings.hud_hide_minimap;
    g_settings.health_regen = !g_settings.health_regen;
    g_settings.show_health = !g_settings.show_health;
    g_settings.text_size = g_settings.text_size == 100 ? 130 : 100;
    g_settings.tone_mapper = !g_settings.tone_mapper;
    g_settings.transparent_gfx_menu = !g_settings.transparent_gfx_menu;
    g_settings.menu_xbox_ab = !g_settings.menu_xbox_ab;
    g_settings.quick_replace_chests = !g_settings.quick_replace_chests;
    g_settings.collectibles_map_koroks = !g_settings.collectibles_map_koroks;
    g_settings.custom_cursor = !g_settings.custom_cursor;
    g_settings.achievements = !g_settings.achievements;
    g_settings.stick_deadzone[0] = atoi(argv[3]) != 0 ? 0.25f : STICK_DEADZONE_DEFAULT;
    g_settings.stick_deadzone[1] = atoi(argv[3]) != 0 ? 0.18f : STICK_DEADZONE_DEFAULT;
    g_settings.ach_popup_style = g_settings.ach_popup_style == ACH_POPUP_CLASSIC ? ACH_POPUP_STEAM : ACH_POPUP_CLASSIC;
    g_settings.ach_progress_popups = !g_settings.ach_progress_popups;
    g_settings.manual_reward_claim = !g_settings.manual_reward_claim;
    g_settings.contact_shadows = g_settings.contact_shadows ? 0 : 50;
    settings_save();
    const bool keep_tone_mapper = g_settings.tone_mapper;  // (the presets set it; the next boot checks the toggle)
    // Potato: no grass, no lens flare, AMD CAS at 80%; another preset brings grass and the flare back
    graphics_preset_apply(GPRESET_POTATO);
    assert(!g_settings.grass && !g_settings.lens_flare && g_settings.sharpening == 8);
    assert(graphics_preset_current() == GPRESET_POTATO);
    assert(g_settings.bloom == 0 && !g_settings.depth_of_field && !g_settings.ambient_occlusion && !g_settings.light_shafts &&
           !g_settings.local_lights && !g_settings.tone_mapper && !g_settings.rt);
    // Potato: no field misalignment after bloom->int conversion (anisotropy/antialias/render_scale)
    assert(g_settings.anisotropy == 0 && g_settings.antialias == AA_OFF && g_settings.render_scale == RSCALE_50);
    graphics_preset_apply(GPRESET_HIGH);
    assert(g_settings.grass && g_settings.lens_flare && graphics_preset_current() == GPRESET_HIGH);
    assert(g_settings.ambient_occlusion && g_settings.light_shafts && g_settings.local_lights && g_settings.tone_mapper);
    // (Sun contact shadows is in no preset: the presets leave it, and it does not make them read as Custom)
    assert(g_settings.contact_shadows == (atoi(argv[3]) != 0 ? 50 : 0));
    // Savage: no fixed high LOD (#1311), the window's size; Savage RT: the same with every ray-traced row at its most
    graphics_preset_apply(GPRESET_SAVAGE);
    assert(!g_settings.fixed_lod && g_settings.render_scale == RSCALE_100 && !g_settings.rt);
    assert(graphics_preset_current() == GPRESET_SAVAGE);
    // Handheld: no field misalignment after bloom->int conversion
    const int keep_lod_bias = g_settings.tex_lod_bias;  // (this preset's own; the next boot checks the file's)
    graphics_preset_apply(GPRESET_HANDHELD);
    assert(g_settings.bloom == 100 && g_settings.anisotropy == 1 && g_settings.antialias == AA_OFF &&
           g_settings.render_scale == RSCALE_100 && !g_settings.rt);
    g_settings.tex_lod_bias = keep_lod_bias;
    graphics_preset_apply(GPRESET_SAVAGE_RT);
    assert(g_settings.rt && g_settings.rt_opaque && g_settings.rt_indirect && g_settings.rt_offscreen && g_settings.rt_local &&
           g_settings.rt_samples == 3 && g_settings.rt_resolution == 1 && g_settings.rt_distance == 2 && !g_settings.fixed_lod);
    assert(graphics_preset_current() == GPRESET_SAVAGE_RT);
    graphics_preset_apply(GPRESET_CONSOLE_RT);
    assert(g_settings.rt && !g_settings.rt_opaque && !g_settings.rt_indirect && !g_settings.rt_local && g_settings.rt_samples == 0 &&
           g_settings.draw_distance == DRAWDIST_ORIGINAL && graphics_preset_current() == GPRESET_CONSOLE_RT);
    graphics_preset_apply(GPRESET_HIGH_RT);  // (one ray a pixel: the filter carries it, 0.7.3)
    assert(g_settings.rt && g_settings.rt_indirect && g_settings.rt_local && g_settings.rt_samples == 0 && graphics_preset_current() == GPRESET_HIGH_RT);
    // (the ambient occlusion's row belongs to no profile: one keeps it as the player has it, and stays itself)
    g_settings.rt_ao = true;
    graphics_preset_apply(GPRESET_SAVAGE_RT);
    assert(g_settings.rt_ao && graphics_preset_current() == GPRESET_SAVAGE_RT);
    g_settings.rt_ao = false;
    assert(graphics_preset_current() == GPRESET_SAVAGE_RT);
    graphics_preset_apply(GPRESET_CONSOLE_RT);
    g_settings.rt_samples = 1;  // (a changed ray-traced row: Custom)
    assert(graphics_preset_current() == -1);
    // Automatic quality (settings.c auto_quality_*): a level over a preset, what is the player's, and undo
    g_settings.sharpening = 0;
    graphics_preset_apply(GPRESET_ORIGINAL);
    uint32_t left;
    assert(auto_quality_level() == AQ_ORIGINAL && auto_quality_shown() == -1 && !g_settings.by_hand);
    assert(__builtin_popcount(auto_quality_apply(AQ_HIGH, false, &left)) == 6 && !left);
    // (High leaves the asynchronous shaders on, so no preset matches: the row says High (automatic))
    assert(g_settings.async_shaders && graphics_preset_current() == -1 && auto_quality_shown() == AQ_HIGH && !g_settings.by_hand);
    g_settings.sharpening = 3;  // (no preset's name depends on it)
    assert(auto_quality_shown() == AQ_HIGH);
    g_settings.sharpening = 0;
    assert(__builtin_popcount(auto_quality_undo()) == 6 && graphics_preset_current() == GPRESET_ORIGINAL && g_settings.auto_level == -1);
    assert(!auto_quality_undo());
    g_settings.rt = true, g_settings.shadow_res = SHADOW_EXTREME;  // (the player's, though nothing was saved yet)
    assert(__builtin_popcount(auto_quality_apply(AQ_HIGH, false, &left)) == 5 && left == AQF_BIT(AQF_SHADOWS));
    assert(g_settings.rt && g_settings.shadow_res == SHADOW_EXTREME && g_settings.by_hand == AQF_BIT(AQF_SHADOWS) && auto_quality_shown() == -1);
    g_settings.render_scale = RSCALE_75;  // (changed since: undo leaves it)
    assert(__builtin_popcount(auto_quality_undo()) == 4 && g_settings.render_scale == RSCALE_75 && g_settings.draw_distance == DRAWDIST_ORIGINAL);
    assert(g_settings.by_hand == (AQF_BIT(AQF_SHADOWS) | AQF_BIT(AQF_RENDER_SCALE)));
    graphics_preset_apply(GPRESET_ORIGINAL);
    assert(!g_settings.by_hand && g_settings.auto_level == -1);
    assert(!auto_quality_same(false));
    g_settings.upscaler = UPSCALE_DLSS;
    // (with it Original + Dynamic is Original: never measured, and not the level it is taken for)
    assert(auto_quality_same(false) == 1u << AQ_ORIGINAL_DYNAMIC && auto_quality_level() == AQ_ORIGINAL);
    assert(__builtin_popcount(auto_quality_apply(AQ_ORIGINAL_DYNAMIC, true, &left)) == 0 && g_settings.upscaler == UPSCALE_DLSS);
    // away and back, with a save in between: the same value, and the player's
    graphics_preset_apply(GPRESET_ORIGINAL);
    char other[512];
    snprintf(other, sizeof other, "%s.hand", argv[1]);
    g_settings.shadow_res = SHADOW_HIGH, assert(settings_save_to(other));
    g_settings.shadow_res = SHADOW_CONSOLE, assert(settings_save_to(other));
    assert(g_settings.by_hand == AQF_BIT(AQF_SHADOWS));
    assert(__builtin_popcount(auto_quality_apply(AQ_HIGH, false, &left)) == 5 && left == AQF_BIT(AQF_SHADOWS));
    assert(settings_save_to(other));
    // ... and both are in the file for the next start
    setenv("SAVAGEWIND_SETTINGS", other, 1);
    g_settings.by_hand = 0, g_settings.auto_level = -1, g_loaded = false;
    settings_load();
    assert(g_settings.by_hand == AQF_BIT(AQF_SHADOWS) && g_settings.auto_level == AQ_HIGH);
    setenv("SAVAGEWIND_SETTINGS", argv[1], 1);
    remove(other);
    graphics_preset_apply(GPRESET_CONSOLE_RT);
    g_settings.rt_samples = 1;
    // the rows: the four, then the ray-traced three only on a card with ray tracing
    assert(graphics_preset_count(-1) == 7 && graphics_preset_id(4, -1) == GPRESET_CONSOLE_RT && graphics_preset_id(7, -1) == -1);
    // (in game only the kind the game started with: four without ray tracing, three with it)
    assert(graphics_preset_count(0) == 4 && graphics_preset_count(1) == 3 && graphics_preset_id(0, 1) == GPRESET_CONSOLE_RT && graphics_preset_row(GPRESET_ORIGINAL, 1) == -1);
    g_rt_card = false;
    // (without ray tracing on the card its rows count for nothing: Console RT reads as Original)
    assert(graphics_preset_count(-1) == 4 && graphics_preset_row(GPRESET_SAVAGE_RT, -1) == -1 && graphics_preset_current() == GPRESET_ORIGINAL);
    graphics_preset_apply(GPRESET_HIGH);
    assert(!g_settings.rt && graphics_preset_current() == GPRESET_HIGH);
    g_rt_card = true;
    // every Draw distance level comes back from the file; of the presets only Savage and Savage RT pick High
    const Settings keep_all = g_settings;
    for (int d = 0; d < DRAWDIST_COUNT; d++) {
        g_settings.draw_distance = d;
        settings_save();
        g_settings.draw_distance = DRAWDIST_ORIGINAL, g_loaded = false;  // (read again, as at the next boot)
        settings_load();
        assert(g_settings.draw_distance == d);
    }
    // How loud the DualSense speaker's sounds stay on the main speakers: 0 % is a value of its own, not "not moved"
    static const int main_in[] = {0, 5, 100, DS_SPEAKER_MAIN_MODE, 250, -7}, main_out[] = {0, 5, 100, DS_SPEAKER_MAIN_MODE, 100, DS_SPEAKER_MAIN_MODE};
    for (int i = 0; i < 6; i++) {
        g_settings.dualsense_speaker_main = main_in[i];
        settings_save();
        g_settings.dualsense_speaker_main = 33, g_loaded = false;
        settings_load();
        assert(g_settings.dualsense_speaker_main == main_out[i]);
    }
    // every achievement popup style comes back, None too; a name this version doesn't know is Classic
    for (int i = 0; i < ACH_POPUP_COUNT; i++) {
        g_settings.ach_popup_style = i;
        settings_save();
        g_settings.ach_popup_style = -1, g_loaded = false;
        settings_load();
        assert(g_settings.ach_popup_style == i);
    }
    assert(!strcmp(g_ach_popup_keys[ACH_POPUP_NONE], "none") && ACH_POPUP_CLASSIC == 0);
    for (int p = 0; p < GPRESET_COUNT; p++) {
        graphics_preset_apply(p);
        assert((g_settings.draw_distance == DRAWDIST_HIGH) == (p == GPRESET_SAVAGE || p == GPRESET_SAVAGE_RT));
    }
    g_settings = keep_all;
    g_settings.tone_mapper = keep_tone_mapper;
    g_settings.grass_quads = false;
    settings_save();
    settings_load();
    assert(!g_settings.grass_quads);
    g_settings.grass_quads = true;
    settings_save();
    // settings_version 9: files as 0.7.2 wrote them (every key, no rt_local, version 7) of the three ray-traced
    // profiles, of the defaults and of 8 rays set by hand
    {
        const Settings keep = g_settings;
        char path[1024];
        snprintf(path, sizeof path, "%s.v7", argv[1]);
        setenv("SAVAGEWIND_SETTINGS", path, 1);
        static const struct { int preset, samples_then, samples_now; bool local_now; int preset_now; } c[] = {
            {GPRESET_CONSOLE_RT, 0, 0, false, GPRESET_CONSOLE_RT},
            {GPRESET_HIGH_RT, 1, 0, true, GPRESET_HIGH_RT},
            {GPRESET_SAVAGE_RT, 3, 3, true, GPRESET_SAVAGE_RT},
            {GPRESET_ORIGINAL, 2, 0, true, GPRESET_ORIGINAL},  // (the defaults: ray tracing off, 4 rays in the file)
            {GPRESET_HIGH_RT, 3, 3, true, -1},                 // (8 rays by hand on High RT: Custom, kept)
        };
        for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
            g_rt_card = true;
            graphics_preset_apply(c[i].preset);
            g_settings.rt_samples = c[i].samples_then;
            settings_save();
            char text[65536], out[65536] = "";
            FILE *f = fopen(path, "r");
            assert(f);
            size_t n = fread(text, 1, sizeof text - 1, f), at = 0;
            fclose(f);
            text[n] = 0;
            bool had_local = false, had_version = false;
            for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
                if (!strncmp(line, "rt_local", 8)) { had_local = true; continue; }
                if (!strncmp(line, "settings_version", 16)) { had_version = true; line = "settings_version = 7"; }
                at += (size_t)snprintf(out + at, sizeof out - at, "%s\n", line);
            }
            assert(had_local && had_version && strstr(out, "rt_samples = "));
            f = fopen(path, "w");
            assert(f);
            fputs(out, f);
            fclose(f);
            g_settings.rt_local = true;  // (a start's default: the file has no such key)
            g_loaded = false;
            settings_load();
            assert(g_settings.rt_samples == c[i].samples_now && g_settings.rt_local == c[i].local_now);
            assert(graphics_preset_current() == c[i].preset_now);
            // (and once saved by this version, loaded as it is)
            settings_save();
            g_loaded = false;
            settings_load();
            assert(g_settings.rt_samples == c[i].samples_now && g_settings.rt_local == c[i].local_now);
        }
        // (a file of this version with 4 rays chosen keeps them)
        graphics_preset_apply(GPRESET_HIGH_RT);
        g_settings.rt_samples = 2;
        settings_save();
        g_loaded = false;
        settings_load();
        assert(g_settings.rt_samples == 2);
        remove(path);
        setenv("SAVAGEWIND_SETTINGS", argv[1], 1);
        g_settings = keep;
    }
    {   // Light colours: a ready colour draws its own colour whatever hue and saturation sit beside it in the settings
        Settings keep = g_settings;
        float a[9], b[9];
        uint8_t ba[LIGHT_COLOUR_BLOCK_BYTES], bb[LIGHT_COLOUR_BLOCK_BYTES];
        for (int k = 0; k < LIGHT_KIND_COUNT; k++) {
            for (int c = 1; c < g_light_colour_count - 1; c++) {
                light_colour_reset(-1);
                light_colour_pick(k, c);  // (as the menu sets it: the table's hue and saturation beside it)
                assert(light_colour_matrix(k, a));
                light_colour_block(ba);
                int *f = light_colour_fields(k);
                f[1] = 200, f[2] = 35;  // (as a file edited by hand may have it)
                assert(light_colour_matrix(k, b) && !memcmp(a, b, sizeof a));
                light_colour_block(bb);
                assert(!memcmp(ba, bb, sizeof ba));
            }
            light_colour_reset(-1);
            light_colour_pick(k, g_light_colour_count - 1);  // (Custom: the settings' own)
            int *f = light_colour_fields(k);
            f[1] = 0, f[2] = 130;
            assert(light_colour_matrix(k, a));
            f[1] = 225;
            assert(light_colour_matrix(k, b) && memcmp(a, b, sizeof a));
        }
        // (which lights the lamps' colour takes: every people's lamps; not a fire, a firefly, a Zora lamp or a shrine's)
        light_colour_reset(-1);
        light_colour_pick(LIGHT_KIND_LAMP, 7);
        static const float lamp[][2] = {{.5f, .2f}, {.65f, .35f}, {.78f, .4f}, {.8f, .4f}, {.8f, .1f}, {.65f, .25f}, {.55f, .1f}, {.6f, .2f}, {.7f, .3f}, {.7071f, .3175f}, {.695f, .29f}};
        static const float not_lamp[][2] = {{.36f, .032f}, {.36f, .06f}, {.3f, .15f}, {.84f, .18f}, {.786f, .087f}, {2.43f, 2.86f}, {10, 20}, {1, 1}};
        for (size_t i = 0; i < sizeof lamp / sizeof *lamp; i++) {
            float c[3] = {100, 100 * lamp[i][0], 100 * lamp[i][1]};
            light_colour_apply(c);
            assert(c[2] > c[0] && c[2] > c[1]);  // (blue)
        }
        for (size_t i = 0; i < sizeof not_lamp / sizeof *not_lamp; i++) {
            float c[3] = {100, 100 * not_lamp[i][0], 100 * not_lamp[i][1]}, was[3];
            memcpy(was, c, sizeof was);
            light_colour_apply(c);
            assert(!memcmp(was, c, sizeof was));
        }
        light_colour_reset(-1);
        assert(!light_colour_matrix(LIGHT_KIND_LAMP, a) && !light_colour_any());
        g_settings = keep;
    }
    printf("PASS: load cursor=%s, toggle and save for next boot; Potato and High presets; 72 fps offered\n", argv[2]);
    {  // a save asked for during a benchmark is written after it, with the player's own values
        settings_save();
        settings_save_hold(true);
        const bool was = g_settings.god_mode;
        g_settings.god_mode = !was;
        settings_save();
        g_settings.god_mode = was;
        const int text = g_settings.menu_text_size == 123 ? 124 : 123;  // (the runs share the file)
        g_settings.menu_text_size = text;
        char line[256], want[32], want_text[32];
        snprintf(want, sizeof want, "god_mode = %d", was);
        snprintf(want_text, sizeof want_text, "menu_text_size = %d", text);
        for (int after = 0; after < 2; after++) {
            if (after) settings_save_hold(false);
            FILE *f = fopen(SETTINGS_FILE, "r");
            assert(f);
            bool god = false, size = false;
            while (fgets(line, sizeof line, f)) {
                god |= !strncmp(line, want, strlen(want));
                size |= !strncmp(line, want_text, strlen(want_text));
            }
            fclose(f);
            assert(god && size == (bool)after);
        }
    }
    printf("PASS: load cursor=%s, toggle and save for next boot; Potato and High presets; 40, 72 and 80 fps offered\n", argv[2]);
}
