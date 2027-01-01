// Control settings use the same field updates as ui/game_options.mm. Window changes are queued to the
// window loop; Vulkan notices VSync/HDR changes at frame begin and recreates its swapchain there.
#include "control.h"
#include "settings.h"
#include "language.h"
#include "looks.h"
#include "nvn/output_scale.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SW_METAL
extern bool rtr_restart_needed(void);  // (nvn/vulkan/raytrace.c)
#endif

void menu_request_window_apply(void);

typedef enum { BOOL, INT, FLOAT, TEXT } Kind;
typedef struct {
    const char *key;
    void *value;
    Kind kind;
    double min, max;
    const char *names; // enum names in numeric order, separated by '|'
} Setting;
#define B(k) {#k, &g_settings.k, BOOL, 0, 1, "off|on"}
#define I(k, lo, hi, names) {#k, &g_settings.k, INT, lo, hi, names}
#define F(k, lo, hi) {#k, &g_settings.k, FLOAT, lo, hi, NULL}
static const Setting settings[] = {
    B(fullscreen), I(window_w, 0, 16384, NULL), I(window_h, 0, 16384, NULL),
    I(upscaler, 0, UPSCALE_COUNT - 1, "off|metalfx|fsr1|fsr3|dlss|fsr4|xess"),
    I(upscale_quality, 0, UPQ_COUNT - 1, "ultra_quality|quality|balanced|performance|ultra_performance|native|dynamic"),
    I(dlss_preset, 0, DLSS_PRESET_OPT_COUNT - 1, "auto|e|k"),
    I(antialias, 0, AA_TAA, "off|smaa|taa"), B(game_fxaa), B(wet_fix), B(rt), B(rt_shadows), B(rt_reflections), B(rt_offscreen), I(rt_samples, 0, 3, NULL), I(rt_distance, 0, 2, "near|medium|far"), B(rt_opaque), B(rt_indirect), B(rt_local), B(rt_ao), I(rt_resolution, 0, 1, "half|full"),
    I(stars, 0, STARS_COUNT - 1, "original|bright|brighter|brightest"),
    I(render_scale, 0, RSCALE_COUNT - 1, "50|75|100|125|150|200"),
    I(anisotropy, 0, 4, "game|2x|4x|8x|16x"), I(tex_lod_bias, 0, TEX_LOD_COUNT - 1, "default|sharp|sharper|ultra"), I(sharpening, 0, 10, NULL),
    I(frame_gen, 0, FG_COUNT - 1, "off|fsr3|dlss"), I(frame_gen_mult, FG_MULT_MIN, FG_MULT_MAX, NULL), I(fg_base_fps, 0, 240, NULL),
    I(reflex, 0, REFLEX_COUNT - 1, "off|on|boost"),
    F(volume, 0, 2), I(audio_output, 0, AUDIO_OUT_COUNT - 1, "stereo|surround_51|headphones_3d"),
    B(reverb), B(movie_audio), B(mute_unfocused),
    I(shrine_sensor_volume, 0, 100, NULL), I(music_volume, 0, 100, NULL), I(voice_volume, 0, 100, NULL),
    I(sfx_volume, 0, 100, NULL), B(unlimited_amiibo),
    I(perf_overlay, 0, PERF_FULL, "off|fps|full"), I(fps_limit, 0, 360, NULL), B(fps_display),
    I(vsync, 0, VSYNC_COUNT - 1, "on|fast|adaptive|off"), B(dpad_move), B(menu_wrap), B(menu_xbox_ab), B(game_menu_swap_ab), B(freecam_sticks), B(guide_menu_button),
    B(controller_unfocused), B(pause_on_pad_loss), I(input_source, 0, INPUT_SOURCE_COUNT - 1, "auto|kbm|controller|controller_mouse"), B(prompts_follow), B(rumble), B(adaptive_triggers), B(dualsense_haptics), B(dualsense_lightbar),
    I(dualsense_speaker_mode, 0, DS_SPEAKER_COUNT - 1, "off|layered|focused"),
    I(dualsense_speaker_volume, DS_SPEAKER_VOL_MIN, DS_SPEAKER_VOL_MAX, NULL),
    I(dualsense_speaker_main, DS_SPEAKER_MAIN_MODE, 100, NULL),
    I(outline_enemies, 0, OUTLINE_COLOURS - 1, "off|red|orange|yellow|green|cyan|blue|pink|white"),
    I(outline_items, 0, OUTLINE_COLOURS - 1, "off|red|orange|yellow|green|cyan|blue|pink|white"), I(outline_width, 1, 8, NULL),
    I(screen_filter, 0, FILTER_COUNT - 1,
      "off|crt|scanlines|composite|tape|mono|lcd|dots|greens|greys|early|mosaic|fewer|smooth|3d"),
    I(screen_filter_strength, 0, 100, NULL), I(screen_filter_size, 2, 24, NULL), I(screen_filter_curve, 0, 100, NULL),
    I(screen_filter_hud, 0, 2, "auto|on|off"),
    I(rumble_strength, RUMBLE_STRENGTH_MIN, RUMBLE_STRENGTH_MAX, NULL),
    {"stick_deadzone[0]", &g_settings.stick_deadzone[0], FLOAT, 0, .5, NULL},
    {"stick_deadzone[1]", &g_settings.stick_deadzone[1], FLOAT, 0, .5, NULL},
    I(rstick_rotation, 0, RSTICK_ROT_COUNT - 1, "off|90|180|270"),
    B(mouse_camera), B(pc_bow), B(custom_cursor), F(mouse_sens, .1, 10), F(mouse_sens_y, .5, 2), B(mouse_invert_y),
    F(motion_sens, .1, 10), I(motion_invert, 0, 3, "off|up_down|left_right|both"),
    F(shrine_stick_sens, .1, 10), I(shrine_stick_invert, 0, 3, "off|up_down|left_right|both"),
    I(button_icons, 0, ICONS_COUNT - 1, "auto|keyboard|xbox|playstation|nintendo|steamdeck"),
    I(button_layout, 0, BUTTON_LAYOUT_COUNT - 1, "auto|nintendo|swap_ab|xbox|swap_xy|gamecube"),
    B(async_shaders), B(precompile_shaders), B(dlss_download), B(xess_download), B(champion_staged_recharge), B(quick_sort), B(quick_drop), B(show_durability), B(quick_replace_chests), B(quick_replace_ground), B(equip_armor_sets), B(discord_rpc), B(album_hq_export), B(achievements), B(achievement_rewards), B(autosave_achievements), B(ach_pause_on_cheats), B(ach_report), I(ach_popup_style, 0, ACH_POPUP_COUNT - 1, "classic|steam|playstation|xbox|none"), B(ach_progress_popups), B(manual_reward_claim),
    I(day_cycle_length, DAY_CYCLE_DEFAULT, DAY_CYCLE_MAX, NULL),
    I(rain_frequency, FORECAST_NORMAL, FORECAST_ALWAYS, "normal|less|more|never|always"),
    I(storm_frequency, FORECAST_NORMAL, FORECAST_ALWAYS, "normal|less|more|never|always"),
    I(rain_intensity, RAIN_NORMAL, RAIN_HEAVIER, "normal|lighter|heavier"),
    I(draw_distance, 0, DRAWDIST_COUNT - 1, "original|medium|high|potato"),
    I(shadow_res, 0, SHADOW_COUNT - 1, "console|high|ultra|extreme|potato"), B(wide_view), B(hud_edges), B(cutscenes_16_9), B(mirrored_world),
    I(hdr, 0, HDR_COUNT - 1, "auto|on|off"), I(hdr_white, 0, 1000, NULL),
    I(hdr_peak_nits, 0, 10000, NULL), I(hdr_game_nits, 0, 1000, NULL), I(hdr_hue, 0, 100, NULL),
    I(hdr_blowout, 0, 100, NULL), I(hdr_sdr_blend, 0, 60, NULL), I(hdr_vanilla_saturation, 0, 100, NULL),
    I(hdr_bloom, 0, 200, NULL), I(hdr_clamp, 0, 1, "bt709|bt2020"),
    I(hdr_tonemapper, 0, 1, "vanilla|renodx"), I(hdr_exposure, 50, 200, NULL),
    I(hdr_highlights, 0, 100, NULL), I(hdr_shadows, 0, 100, NULL), I(hdr_contrast, 0, 100, NULL),
    I(hdr_saturation, 0, 100, NULL), I(hdr_highlight_saturation, 0, 100, NULL), I(hdr_flare, 0, 100, NULL),
    I(hdr_gamma, 0, 2, "none|2.2|bt1886"),
    I(hdr_ui_nits, 0, 1000, NULL),
    I(sparse_heap, 0, SPARSE_HEAP_COUNT - 1, "auto|on|off"),
    I(fov, 50, 200, NULL), I(hud_size, 0, 150, NULL), I(text_size, 85, 150, NULL), B(dynamic_hud),
    B(hud_hide_hearts), B(hud_hide_stamina), B(hud_hide_abilities), B(hud_hide_minimap),
    B(hud_hide_sensors), B(hud_hide_enemy_bars), B(hud_hide_awareness), B(hud_hide_prompts), B(hud_hide_master_mode),
    B(transparent_gfx_menu),
    I(menu_speed, 70, 300, NULL), I(bloom, 0, 200, NULL), B(depth_of_field),
    B(map_zoom_blur), B(menu_blur),
    B(ambient_occlusion), I(finer_ao, 0, FINER_AO_COUNT - 1, "off|full|half"), B(debanding), B(vignette), B(film_grain), I(contact_shadows, 0, 100, NULL), B(volumetric_fog), B(local_lights), B(light_shafts),
    B(grass), B(cut_grass), I(wind_strength, WIND_STRENGTH_MIN, WIND_STRENGTH_MAX, NULL), B(grass_quads), I(grass_distance, 0, GRASS_DIST_COUNT - 1, "auto|potato|original|medium|high"), B(lens_flare), B(tone_mapper), B(fast_fma),I(color_exposure, -20, 20, NULL), I(color_contrast, -50, 50, NULL),
    I(color_saturation, -100, 100, NULL), I(color_temperature, -100, 100, NULL),
    I(color_tint, -100, 100, NULL),
    I(lamp_colour, 0, 10, NULL), I(lamp_hue, 0, 355, NULL), I(lamp_saturation, 0, 200, NULL), I(lamp_strength, 25, 300, NULL),
    I(fire_colour, 0, 10, NULL), I(fire_hue, 0, 355, NULL), I(fire_saturation, 0, 200, NULL), I(fire_strength, 25, 300, NULL),
    I(cycle_colour, 0, 10, NULL), I(cycle_hue, 0, 355, NULL), I(cycle_saturation, 0, 200, NULL), I(cycle_strength, 25, 300, NULL),
    {"color_lut", g_settings.color_lut, TEXT, 0, 0, NULL},
    {"look_head", g_settings.look_head, TEXT, 0, 0, NULL}, {"look_upper", g_settings.look_upper, TEXT, 0, 0, NULL},
    {"look_lower", g_settings.look_lower, TEXT, 0, 0, NULL},
    {"discord_app_id", g_settings.discord_app_id, TEXT, 0, 0, NULL},
    {"wrapper_cmd", g_settings.wrapper_cmd, TEXT, 0, 0, NULL},
    I(color_look, 0, LOOK_MOST, NULL), I(color_lut_strength, 0, 100, NULL), B(color_lut_set), B(no_weapon_wear),
    I(weapon_wear, WEAPON_WEAR_MIN, WEAPON_WEAR_MAX, NULL), B(infinite_arrows),
    B(infinite_stamina), B(infinite_rupees), I(item_multiplier, 1, 8, NULL), B(free_sprint), B(improved_horse), B(cycle_on_water), B(collectibles_map_koroks), B(collectibles_map_shrines), B(collectibles_map_bosses), B(collectibles_map_chests), B(map_atlas), B(map_atlas_all), B(map_atlas_left), B(show_all_places), B(more_stamps), I(map_pins, 0, 2, "off|map|world"), B(map_clear_rate), B(cook_great_success), B(skip_travel_anim), B(no_enemy_regen), I(weather, 0, WEATHER_COUNT - 1,
                           "game|no_rain|no_storms|clear|cloudy|rain|heavy_rain|snow|heavy_snow|thunderstorm|thunder_rain|sun_shower"),
    B(god_mode), B(health_regen), B(no_fall_damage), B(sensor_plus_early), B(korok_sensor), B(sensor_shrines_too), B(compendium_default_pictures), B(show_health), B(enemy_hp_numbers), B(one_hit_kill), B(silent_link), B(hero_soul_wind), B(hero_soul_electric), B(hero_soul_fire),
    B(hero_soul_water), B(blss), B(champion_no_cd), B(resist_shock), B(resist_ice), B(resist_fire), B(resist_cold), B(resist_heat), I(run_speed, 50, 300, NULL), I(sprint_speed, 50, 300, NULL), I(swim_speed, 50, 300, NULL), I(climb_speed, 50, 300, NULL), I(cryonis_blocks, 3, CRYONIS_MAX, NULL), B(horse_call_anywhere), B(enemies_chase_far), B(no_rain_slip), B(skip_cutscenes), B(no_bullet_time), I(damage_taken, 25, 400, NULL), I(damage_dealt, 25, 400, NULL),
    I(stamina_drain, 25, 400, NULL),
    I(game_speed, 50, 200, NULL),
    I(text_language, 0, 0, NULL), I(voice_language, 0, 0, NULL), B(save_backups), B(stick_cam_on), I(stick_cam_x, STICK_CAM_MIN, STICK_CAM_MAX, NULL),
    I(stick_cam_y, STICK_CAM_MIN, STICK_CAM_MAX, NULL), B(toggle_zl), B(toggle_zr), B(toggle_sprint), I(menu_text_size, 80, 150, NULL),
    B(old_ui), B(menu_remember_pos), B(auto_continue), I(loading_time, 0, 15, NULL), B(game_over_continue), B(more_armor), B(menu_tip_seen), B(camera_keep_stealth),
};
#undef B
#undef I
#undef F

static const Setting *find(const char *key) {
    if (!strcmp(key, "fps")) key = "fps_limit";
    if (!strcmp(key, "left_stick_deadzone")) key = "stick_deadzone[0]";
    if (!strcmp(key, "right_stick_deadzone")) key = "stick_deadzone[1]";
    for (size_t i = 0; i < sizeof settings / sizeof *settings; i++)
        if (!strcmp(key, settings[i].key)) return &settings[i];
    return NULL;
}
static bool is(const Setting *s, const char *key) { return !strcmp(s->key, key); }

static int named(const char *names, const char *value) {
    if (!names) return -1;
    for (int i = 0; ; i++) {
        const char *end = strchr(names, '|');
        size_t n = end ? (size_t)(end - names) : strlen(names);
        if (strlen(value) == n && !strncmp(names, value, n)) return i;
        if (!end) return -1;
        names = end + 1;
    }
}
static void emit(const Setting *s, ControlReply *r) {
    if (s->kind == TEXT) { control_field_str(r, s->key, s->value); return; }
    if (s->kind == BOOL) { control_field_bool(r, s->key, *(bool *)s->value); return; }
    if (s->kind == FLOAT) { control_field_num(r, s->key, *(float *)s->value); return; }
    int v = *(int *)s->value;
    const char *name = s->names;
    for (int i = 0; name && i < v; i++)
        if ((name = strchr(name, '|'))) name++;  // (no name for it in the list: its number, below)
    if (name && v >= 0 && v <= s->max) {
        size_t n = strcspn(name, "|");
        char buf[64];
        memcpy(buf, name, n); buf[n] = 0;
        control_field_str(r, s->key, buf);
    } else control_field_int(r, s->key, v);
}
static void window_size_reply(ControlReply *r) {
    char buf[48];
    if (!g_settings.window_w && !g_settings.window_h) strcpy(buf, "default");
    else snprintf(buf, sizeof buf, "%dx%d", g_settings.window_w, g_settings.window_h);
    control_field_str(r, "window_size", buf);
}
static void cmd_get(int argc, char **argv, ControlReply *r) {
    if (argc > 2) { control_fail(r, "Usage: get [key]"); return; }
    if (argc == 2) {
        if (!strcmp(argv[1], "window_size")) { window_size_reply(r); return; }
        const Setting *s = find(argv[1]);
        if (!s) control_fail(r, "Unknown setting: %s", argv[1]);
        else emit(s, r);
    } else {
        for (size_t i = 0; i < sizeof settings / sizeof *settings; i++) emit(&settings[i], r);
        window_size_reply(r);
    }
}
static void cmd_set(int argc, char **argv, ControlReply *r) {
    if (argc != 3) { control_fail(r, "Usage: set <key> <value>"); return; }
    if (!strcmp(argv[1], "window_size")) {
        int w = 0, h = 0;
        if (strcmp(argv[2], "default")) {
            char *end;
            errno = 0;
            long width = strtol(argv[2], &end, 10);
            if (end == argv[2] || *end != 'x' || errno || width < 320 || width > 16384) {
                control_fail(r, "window_size must be default or WIDTHxHEIGHT (320 to 16384 by 200 to 16384)"); return;
            }
            const char *height_start = end + 1;
            errno = 0;
            long height = strtol(height_start, &end, 10);
            if (end == height_start || *end || errno || height < 200 || height > 16384) {
                control_fail(r, "window_size must be default or WIDTHxHEIGHT (320 to 16384 by 200 to 16384)"); return;
            }
            w = (int)width; h = (int)height;
        }
        g_settings.window_w = w; g_settings.window_h = h;
        menu_request_window_apply();
        window_size_reply(r);
        control_field_str(r, "applied", "live");
        return;
    }
    if (!strcmp(argv[1], "hdr_preset")) {  // (0 Off, 1..3 a saved slot: apply the whole look)
        int v = atoi(argv[2]);
        if (v < 0 || v > 3) { control_fail(r, "hdr_preset must be 0 (Off) or 1..3"); return; }
        hdr_look_apply(v);
        char buf[32];
        snprintf(buf, sizeof buf, "%d", v);
        control_field_str(r, "hdr_preset", buf);
        control_field_str(r, "applied", "live");
        return;
    }
    const Setting *s = find(argv[1]);
    if (!s) { control_fail(r, "Unknown setting: %s", argv[1]); return; }
    // These need paired window dimensions, file discovery, or are bookkeeping rather than menu options.
    if (is(s, "window_w") || is(s, "window_h")) {
        control_fail(r, "Width and height must change together: use window_size WIDTHxHEIGHT or default"); return;
    }
    if (s->kind == TEXT) {
        control_fail(r, is(s, "discord_app_id")
                            ? "Discord application ID is only available in Gameplay options or savagewind.ini"
                        : is(s, "wrapper_cmd")
                            ? "Wrapper command is only available in Launch options or savagewind.ini"
                            : "LUT selection is only available in the Colour menu");
        return;
    }
    if (is(s, "color_lut_set") || is(s, "menu_tip_seen")) {
        control_fail(r, "%s is read-only", s->key); return;
    }
#ifdef SW_METAL
    if (is(s, "anisotropy") || is(s, "sharpening") || is(s, "frame_gen") || is(s, "frame_gen_mult") || is(s, "reflex") ||
        is(s, "game_fxaa") ||
        !strncmp(s->key, "color_", 6) || is(s, "hdr") || is(s, "hdr_white") || is(s, "vsync")) {
        control_fail(r, "%s is not supported by this backend", s->key); return;
    }
#endif
    double value;
    int n = named(s->names, argv[2]);
    if (s->kind == BOOL && !strcmp(argv[2], "true")) n = 1;
    if (s->kind == BOOL && !strcmp(argv[2], "false")) n = 0;
    if (is(s, "finer_ao") && (!strcmp(argv[2], "on") || !strcmp(argv[2], "true"))) n = FINER_AO_FULL;  // (it was a switch)
    if (is(s, "finer_ao") && !strcmp(argv[2], "false")) n = FINER_AO_OFF;
    if (is(s, "fps_limit") && (!strcmp(argv[2], "off") || !strcmp(argv[2], "unlimited"))) n = 0;
    bool text = is(s, "text_language"), voice = is(s, "voice_language");
    int languages = text ? language_text_count() : voice ? g_nvoice_languages : 0;
    if (text || voice) {
        if (!strcmp(argv[2], text ? "auto" : "text")) n = 0;
        for (int i = 1; i < languages; i++) {
            if (!strcmp(argv[2], text ? language_text_key(i) : g_voice_languages[i].folder) ||
                !strcmp(argv[2], text ? g_text_languages[i].name : g_voice_languages[i].name)) n = i;
        }
    }
    if (n >= 0) value = n;
    else {
        char *end;
        errno = 0;
        value = strtod(argv[2], &end);
        if (end == argv[2] || *end || errno || !isfinite(value)) {
            control_fail(r, "%s must be %s", s->key, s->names ? s->names :
                         text ? "a text language index or folder (auto for system)" :
                         voice ? "a voice language index or folder (text to follow text)" : "a finite number"); return;
        }
    }
    double max = languages ? languages - 1 : s->max;
    if (value < s->min || value > max || (s->kind != FLOAT && value != floor(value))) {
        control_fail(r, "%s must be %s from %g to %g%s%s", s->key,
                     s->kind == FLOAT ? "a number" : "an integer", s->min, max,
                     s->names ? " or " : "", s->names ? s->names : ""); return;
    }
    int v = (int)value;
    if (is(s, "fps_limit")) {
        const int *fps;
        int nfps = fps_choices(&fps);
        bool offered = false;
        for (int i = 0; i < nfps; i++) offered |= fps[i] == v;
        if (!offered) {
            char list[96] = "";
            for (int i = 0; i < nfps; i++)
                snprintf(list + strlen(list), sizeof list - strlen(list), "%s%d", i ? ", " : "", fps[i]);
            control_fail(r, "fps must be one of %s%s", list, settings_handheld() ? "" : " (0: unlimited)");
            return;
        }
    }
    if (is(s, "hdr_white") && v != 0 && v < 80) {
        control_fail(r, "hdr_white must be 0 (automatic) or 80 to 1000 nits"); return;
    }
    if (is(s, "hdr_peak_nits") && v != 0 && v < 80) {
        control_fail(r, "hdr_peak_nits must be 0 (not set yet: read the ICC peak on the next start) or 80 to %g nits",
                     s->max); return;
    }
    if ((is(s, "hdr_game_nits") || is(s, "hdr_ui_nits")) && v != 0 && v < 80) {
        control_fail(r, "%s must be 0 (the default) or 80 to %g nits", s->key, s->max); return;
    }
    if (is(s, "upscaler") && !upscaler_available(v)) {
        control_fail(r, "Upscaler unavailable"); return;
    }
    if (is(s, "upscale_quality") && !upscale_modes_available()) {
        control_fail(r, "Quality modes unavailable"); return;
    }
    if (is(s, "dlss_preset")) {
        control_fail(r, "dlss_preset can only be changed in Savage Wind Configuration with the game closed"); return;
    }
    if (is(s, "more_armor")) {
        control_fail(r, "more_armor can only be changed in Savage Wind Configuration with the game closed"); return;
    }
#ifdef SW_METAL
    if (is(s, "antialias") && v == AA_TAA) {
        control_fail(r, "TAA requires the Vulkan backend"); return;
    }
#endif
    if (s->kind == BOOL) *(bool *)s->value = value != 0;
    else if (s->kind == FLOAT) *(float *)s->value = (float)value;
    else if (s->value == &g_settings.rain_frequency || s->value == &g_settings.storm_frequency ||
             s->value == &g_settings.rain_intensity) settings_set_weather_forecast_option(s->value, v);
    else *(int *)s->value = v;
    if (is(s, "hdr_peak_nits") || is(s, "hdr_game_nits") || is(s, "hdr_ui_nits")) hdr_look_init_peak();
    if (is(s, "fullscreen")) menu_request_window_apply();
    // Do not call settings_save(): file I/O on the presenting thread would block. A menu save may persist these.
    emit(s, r);
    // Ray tracing runs as it started (raytrace.c): a change to these rows waits for the next start, and a test that
    // compares pictures before and after it would compare one state with itself.
    bool rt_waits = false;
#ifndef SW_METAL
    rt_waits = !strncmp(s->key, "rt", 2) && (s->key[2] == 0 || s->key[2] == '_') && rtr_restart_needed();
#endif
    control_field_str(r, "applied",
                      text || voice || rt_waits || is(s, "precompile_shaders") ? "needs_restart" : "live");
}
void control_settings_init(void) {
    static const ControlCmd get[] = {
        {"get", "[key]", "List the settings or show one", cmd_get, CONTROL_PLAYER | CONTROL_READ},
    };
    static const ControlCmd set[] = {
        {"set", "<key> <value>", "Change a setting", cmd_set, 0},
    };
    control_register(get, 1);
    if (control_enabled()) control_register(set, 1);
}
