#include "settings.h"
#include "auto_quality.h"
#include "auto_quality_plan.h"
#include "light_colour.h"
#include "looks.h"
#include "gpu_select.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "input_bind.h"
#include "language.h"
#include "handheld.h"

bool fsr3_upscaler_enabled(void);  // (nvn/output_scale.c: SAVAGEWIND_FSR3=0 hides FSR 3 / 4)

#define SETTINGS_FILE settings_file()

// SAVAGEWIND_SETTINGS=<path>: another settings file (test runs never touch the player's savagewind.ini)
const char *settings_file(void) {
    const char *e = getenv("SAVAGEWIND_SETTINGS");
    return e && *e ? e : "savagewind.ini";
}

const char *const g_filter_keys[FILTER_COUNT] = {"off", "crt", "scanlines", "composite", "tape", "mono", "lcd", "dots", "greens",
                                                 "greys", "early", "mosaic", "fewer", "smooth", "3d"};

Settings g_settings = {
    .auto_level = -1,
    .retain_manual_saves = false,  // (off by default: each manual save kept takes about 1 MB, with no cap)
    .fullscreen = false,
    .volume = 1.0f,
    .reverb = true,
    .movie_audio = true,
    .mute_unfocused = false,
    .shrine_sensor_volume = 100,
    .music_volume = 100,
    .voice_volume = 100,
    .sfx_volume = 100,
    .tilinkbeats_playlist = TILINKBEATS_DEFAULT_PLAYLIST,
    .tilinkbeats_volume = 40,
    .rumble = true,
    .rumble_strength = RUMBLE_STRENGTH_DEFAULT,
    .dualsense_speaker_mode = DS_SPEAKER_OFF,
    .dualsense_speaker_volume = DS_SPEAKER_VOL_DEFAULT,
    .dualsense_speaker_main = DS_SPEAKER_MAIN_MODE,
    .freecam_sticks = true,
    .guide_menu_button = true,
    .controller_unfocused = false,
    .pause_on_pad_loss = false,
    .input_source = INPUT_SOURCE_AUTO,
    .stamina_drain = 100,
    .game_speed = 100,
    .damage_taken = 100,
    .damage_dealt = 100,
    .perfect_dodge_window = 100,
    .run_speed = 100,
    .sprint_speed = 100,
    .swim_speed = 100,
    .climb_speed = 100,
    .cryonis_blocks = 3,
    .perfect_guard_window = 100,
    .colour_vision_strength = COLOUR_VISION_STRENGTH_DEFAULT,
    .weapon_wear = 100,
    .item_multiplier = 1,
    .upscaler = UPSCALE_DEFAULT,  // (Off: the window's resolution; MetalFX on macOS)
    .upscale_quality = UPQ_QUALITY,
    .dlss_preset = DLSS_PRESET_OPT_AUTO,
    .game_fxaa = true,
    .anisotropy = 1,  // (2x: the Original graphics preset)
    .render_scale = RSCALE_100,
    .mouse_camera = true,
    .pc_cursor = true,
    .custom_cursor = true,
    .mouse_sens = MOUSE_SENS_DEFAULT,
    .mouse_sens_y = 1.0f,
    .motion_sens = 1.0f,
    .motion_sens_y = 1.0f,
    .shrine_stick_sens = 1.0f,
    .pc_gyro = true,
    .gyro_scene = true,
    .stick_cam_x = STICK_CAM_DEFAULT,
    .stick_cam_y = STICK_CAM_DEFAULT,
    .stick_deadzone = {STICK_DEADZONE_DEFAULT, STICK_DEADZONE_DEFAULT},
    .rstick_rotation = RSTICK_ROT_0,
    .fps_limit = FPS_DEFAULT,
    .precompile_shaders = true,
    .dlss_download = true,
    .xess_download = true,
    .start_in_config = true,
    .start_picture = START_PICTURE_SCREENSHOT,
    .boot_picture = true,
    .check_updates = true,
    .swmm_mods = true,
    .async_shaders = true,
    .vsync = VSYNC_DEFAULT,
    .gpu = -1,
    .wide_view = true,
    .rt_shadows = true, .rt_reflections = true, .rt_offscreen = true, .rt_samples = 0, .rt_distance = 2, .rt_opaque = true, .rt_indirect = true, .rt_local = true,  // (Video > Ray tracing itself: off)
    .stars = STARS_BRIGHTEST,  // (Video > Stars: the player test picked x8; the game's own barely show on PC)
    .hud_edges = false,
    .cutscenes_16_9 = false,
    .hdr_peak_nits = 0,  // (not set yet: the first start reads the ICC peak, else 1000; then it is a normal setting)
    .hdr_game_nits = 203,  // (HGIG reference white)
    .hdr_ui_nits = 203,    // (the HUD/menu; HGIG reference white by default)
    .hdr_hue = 70,         // (RenoDX BOTW's default highlight hue/purity transfer)
    .hdr_blowout = 65,     // (RenoDX BOTW's default SDR highlight desaturation/purity)
    .hdr_sdr_blend = 18,   // (RenoDX BOTW's default extended-curve pivot, percent)
    .hdr_vanilla_saturation = 100,  // (the game's own saturation grade)
    .hdr_bloom = 100,      // (the game's own bloom)
    .hdr_clamp = 0,        // (BT.709, as the game's own grade)
    .hdr_tonemapper = 1,   // (RenoDX PsychoV, the BOTW mod's default and its "RenoDRT" label)
    .hdr_exposure = 100,   // (the mod's ColorGradeExposure default)
    .hdr_highlights = 50,  // (the mod's ColorGradeHighlights default)
    .hdr_shadows = 50,     // (the mod's ColorGradeShadows default)
    .hdr_contrast = 50,    // (the mod's ColorGradeContrast default)
    .hdr_saturation = 50,  // (the mod's ColorGradeSaturation default)
    .hdr_highlight_saturation = 50,  // (the mod's ColorGradeHighlightSaturation default)
    .hdr_flare = 0,        // (the mod's ColorGradeFlare default)
    .hdr_gamma = 0,        // (the mod's ToneMapGammaCorrection default)
    .hdr_look = {          // (Video > HDR preset 1..3; all three start as the mod's defaults)
        {1, 100, 50, 50, 50, 50, 50, 0, 70, 65, 18, 100, 100, 0, 0, 0, 0, 0},
        {1, 100, 50, 50, 50, 50, 50, 0, 70, 65, 18, 100, 100, 0, 0, 0, 0, 0},
        {1, 100, 50, 50, 50, 50, 50, 0, 70, 65, 18, 100, 100, 0, 0, 0, 0, 0},
    },
    .hdr_preset = 1,       // (Preset 1: the mod's defaults)
    .hdr_clip_nits = 0,    // (legacy: the final cap is hdr_peak_nits)
    .fov = 100,
    .hud_size = 100,
    .text_size = 100,
    .menu_speed = 100,
    .menu_text_size = 100,
    .old_ui = false,
    .menu_remember_pos = false,
    .day_cycle_length = DAY_CYCLE_DEFAULT,
    .color_lut_strength = 100,
    .screen_filter_strength = 100,
    .outline_width = 3,
    .screen_filter_size = 5,
    .haze = 100,
    .haze_low = -1,
    .volumetric_fog = false,
    .bloom = 100,
    .depth_of_field = true,
    .map_zoom_blur = true,
    .menu_blur = true,
    .cut_grass = true,
    .wind_strength = 100,
    .ambient_occlusion = true,
    .finer_ao = FINER_AO_OFF,
    .debanding = false,
    .vignette = false,
    .film_grain = false,
    .local_lights = true,
    .lamp_hue = 30, .lamp_saturation = 100, .lamp_strength = 100, .fire_hue = 30, .fire_saturation = 100, .fire_strength = 100,
    .cycle_hue = 30, .cycle_saturation = 100, .cycle_strength = 100,
    .light_shafts = true,
    .grass = true,
    .grass_quads = true,
    .lens_flare = true,
    .tone_mapper = true,
    .achievements = false,  // (off by default since version 6: Options > Gameplay > Achievements turns them on)
    .achievement_rewards = false,
    .fast_fma = true,
};

static const char *const k_vsync[VSYNC_COUNT] = {"on", "fast", "adaptive", "off"};  // (VSYNC_*: the ini's words)
static const char *const k_hdr[HDR_COUNT] = {"auto", "on", "off"};             // (HDR_*)
static const char *const k_sparse_heap[SPARSE_HEAP_COUNT] = {"auto", "on", "off"};
static const char *const k_scene_copies[SCENE_COPIES_COUNT] = {"auto", "fast", "exact"};  // (SCENE_COPIES_*)
static const char *const k_tex_lod_bias[TEX_LOD_COUNT] = {"default", "sharp", "sharper", "ultra"};
static const char *const k_grass_dist[GRASS_DIST_COUNT] = {"auto", "potato", "original", "medium", "high"};
static const char *const k_fsmode[FSMODE_COUNT] = {"auto", "borderless", "exclusive"};  // (FSMODE_*)
static const char *const k_audio_out[AUDIO_OUT_COUNT] = {"stereo", "surround_51", "headphones_3d"};  // (AUDIO_OUT_*)
const char *const g_ach_popup_keys[ACH_POPUP_COUNT] = {"classic", "steam", "playstation", "xbox", "none"};

// settings_version 2 (2026-10-19): the upscaler's mode, the window size and the 300% mouse default. Older files: their
// "resolution" (the internal resolution, removed) gives the upscaler's mode, and a mouse sensitivity at the old
// default (100%) becomes the new one.
// settings_version 3 (2026-10-20): the upscaler sets the 3D image's resolution (AMD FSR 1 renders it smaller). Before,
// "fsr1" (the default) only scaled the finished 1920x1080 image to a bigger window: older files load it as Off, so
// nobody drops below the window's resolution unasked, except version-1 files whose internal resolution was a share of
// the display (75%, 50%, 25%: they keep FSR 1 at the nearest mode).
// settings_version 4 (2026-11-01): "Asynchronous shaders" is on by default: with the shaders precompiled, the pipeline
// list pre-warmed at start and the cheap links done inline (exec.c link_now), a draw only skips a frame for a real
// shader compile, and the draws that must not be skipped (one-shot targets, texture arrays, compute) wait. Older files
// have the old default (off) written in them: version 3 files take the new default (a player who turned it on keeps
// it; one who left it off was on the default, since the menu wrote every key).
// settings_version 5 (2026-11-29): the Savage presets no longer turn on "Fixed high LOD". It took the far models to
// FAR_MAX (1.5x) over High's actors (1.2x), and the game then left nearby actors out (#1311: rocks and houses popping
// in by Rito Village, a platform of the scaffold by Woodland Tower vanishing underfoot). Older files on a Savage preset
// as it was (Fixed high LOD on, everything else the preset's) have it turned off; one set by hand elsewhere stays.
// The option itself was removed on 2026-12-02 (#1395): every file now plays without it.
// settings_version 7 (2026-12-11): bloom is now adjustable 0-200% (was on/off). Old files with bloom=1 become 100%.
// settings_version 9 (2026-12-21, 0.7.3; 8 is another change's): ray tracing traces one ray a pixel by default (the
// filter over the frames leaves it looking as four do) and has a row for lamp and torch shadows, on by default. The
// menu wrote every key, so an older file has rt_samples whether or not its player chose it, and has no rt_local:
// one on Console RT as it was keeps lamp shadows off (the profile's), one on High RT as it was (2 rays) goes to
// 1 ray with the profile, and elsewhere the old default of 4 rays becomes 1. Other values stay, Savage RT's 8 too.
#define SETTINGS_VERSION 9
// settings_version 8 (2026-12-21): sparse_heap = off was written by itself on Intel GPUs without strict nonresident access
// (#1554), and by hand for crashes while the game's memory was shared piece by piece (#619, #596). Neither is left: older
// files go back to auto, which shares the whole heap where there is memory for it, as off does.

static const char *const k_drawdist[DRAWDIST_COUNT] = {"original", "medium", "high", "potato"};  // (DRAWDIST_*)

const char *const g_weather_keys[WEATHER_COUNT] = {"game", "no_rain", "no_storms", "clear", "cloudy", "rain",
                                                   "heavy_rain", "snow", "heavy_snow", "thunderstorm", "thunder_rain",
                                                   "sun_shower"};  // (weather; settings.h)
const char *const g_colour_vision_keys[COLOUR_VISION_COUNT] = {"off", "protanopia", "deuteranopia", "tritanopia"};
static const char *const k_icons[ICONS_COUNT] = {"auto", "keyboard", "xbox", "playstation", "nintendo", "steamdeck"};
const char *const g_motion_source_keys[MOTION_SOURCE_COUNT] = {"auto", "controller", "dsu", "off"};
const char *const g_input_source_keys[INPUT_SOURCE_COUNT] = {"auto", "kbm", "controller", "controller_mouse"};

static const char *const k_button_layout[BUTTON_LAYOUT_COUNT] = {"auto", "nintendo", "swap_ab", "xbox", "swap_xy", "gamecube"};
static const char *const k_rstick_rot[RSTICK_ROT_COUNT] = {"off", "90", "180", "270"};
static const char *const k_ds_speaker[DS_SPEAKER_COUNT] = {"off", "layered", "focused"};

static const char *const k_quality[UPQ_COUNT] = {"ultra_quality", "quality", "balanced", "performance", "ultra_performance",
                                                 "native", "dynamic"};

static const char *const k_text_speed[TEXT_SPEED_COUNT] = {"normal", "fast", "instant"};
static const char *const k_forecast_frequency[FORECAST_FREQUENCY_COUNT] = {"normal", "less", "more", "never", "always"};
static const char *const k_rain_intensity[RAIN_INTENSITY_COUNT] = {"normal", "lighter", "heavier"};

// Publish the three menu settings together for WeatherJob, which can update on a different thread.
static atomic_uint weather_forecast_options;

static unsigned weather_forecast_options_value(void) {
    return g_settings.rain_frequency + FORECAST_FREQUENCY_COUNT *
        (g_settings.storm_frequency + FORECAST_FREQUENCY_COUNT * g_settings.rain_intensity);
}

static void weather_load_forecast_options(void) {
    atomic_store_explicit(&weather_forecast_options, weather_forecast_options_value(), memory_order_relaxed);
}

unsigned settings_weather_forecast_options(void) {
    return atomic_load_explicit(&weather_forecast_options, memory_order_relaxed);
}

unsigned settings_take_weather_refresh(void) {
    return atomic_fetch_and_explicit(&weather_forecast_options, ~FORECAST_REFRESH_PENDING, memory_order_acq_rel);
}

void settings_set_weather_forecast_option(int *setting, int value) {
    if (*setting == value) return;
    *setting = value;
    atomic_store_explicit(&weather_forecast_options, weather_forecast_options_value() | FORECAST_REFRESH_PENDING,
                          memory_order_release);
}

static int forecast_option(const char *value, const char *const *keys, int count) {
    for (int i = 0; i < count; i++)
        if (!strcmp(value, keys[i])) return i;
    return 0;
}

// Debug overrides seed this boot's options; the Controls switches can still change them at once.
static void pc_controls_env(void) {
    const char *cursor = getenv("SAVAGEWIND_PC_CURSOR");
    if (cursor) g_settings.pc_cursor = atoi(cursor) != 0;
}

// SAVAGEWIND_PC_GYRO / SAVAGEWIND_GYRO_SCENE=0|1: the two shrine apparatus switches at start (Controls changes them)
static void gyro_startup_overrides(void) {
    const char *v = getenv("SAVAGEWIND_PC_GYRO");
    if (v && *v) g_settings.pc_gyro = atoi(v) != 0;
    v = getenv("SAVAGEWIND_GYRO_SCENE");
    if (v && *v) g_settings.gyro_scene = atoi(v) != 0;
}
void settings_fps_for_display(float hz) {
    if (!g_settings.fps_display || hz < 20) return;
    // The display's own rate, not the nearest one of the menu's list: a 210 Hz monitor stayed at 165, a 72 Hz one at 60 (#661).
    int best = (int)(hz + 0.5f);
    if (best > 360) best = 360;  // (framepace.c FPS_CEILING)
    if (g_settings.fps_limit != best) LOG("[settings] frame rate %d (Match display: %.0f Hz)\n", best, hz);
    g_settings.fps_limit = best;
}

static const Handheld *handheld(void) {
    static Handheld h;
    static bool done;
    if (!done) {
        h = handheld_detect(), done = true;
        if (h.on) LOG("[settings] PC handheld%s, screen %d x %d\n", h.deck ? " (Steam Deck)" : "", h.w, h.h);
    }
    return &h;
}
bool settings_handheld(void) { return handheld()->on; }
bool settings_steam_deck(void) { return handheld()->deck; }
bool settings_handheld_size(int *w, int *h) {
    if (handheld()->w <= 0) return false;
    *w = handheld()->w, *h = handheld()->h;
    return true;
}

int settings_aa_row(void) {
    return g_settings.antialias == AA_TAA ? AA_ROW_TAA : g_settings.antialias == AA_SMAA ? AA_ROW_SMAA
         : g_settings.game_fxaa ? AA_ROW_FXAA : AA_ROW_OFF;
}
void settings_aa_row_set(int row) {
    g_settings.antialias = row == AA_ROW_TAA ? AA_TAA : row == AA_ROW_SMAA ? AA_SMAA : AA_OFF;
    g_settings.game_fxaa = row == AA_ROW_FXAA;
}

int fps_choices(const int **list) {
    static const int pc[] = FPS_CHOICES, hh[] = FPS_CHOICES_HANDHELD, fast[] = FPS_CHOICES_HANDHELD_FAST;
    static int h_list[FPS_CHOICES_MAX];
    _Static_assert(sizeof pc / sizeof pc[0] <= FPS_CHOICES_MAX, "");
    _Static_assert(sizeof hh / sizeof hh[0] + sizeof fast / sizeof fast[0] <= FPS_CHOICES_MAX, "");
    if (!settings_handheld()) {
        *list = pc;
        return (int)(sizeof pc / sizeof pc[0]);
    }
    extern float winsize_refresh_rate(void);
    float hz = winsize_refresh_rate();
    int n = 0;
    for (size_t i = 0; i < sizeof hh / sizeof hh[0]; i++) h_list[n++] = hh[i];
    for (size_t i = 0; i < sizeof fast / sizeof fast[0]; i++)
        if (hz <= 0 || fast[i] <= hz + 0.5f) h_list[n++] = fast[i];
    *list = h_list;
    return n;
}

// The first start on a handheld, also with settings from before this: the handheld's preset, full screen at its size
static void handheld_first_setup(void) {
    if (!settings_handheld() || g_settings.handheld_setup) return;
    g_settings.handheld_setup = true;
    graphics_preset_apply(GPRESET_HANDHELD);
    g_settings.fullscreen = true;
    g_settings.window_w = g_settings.window_h = 0;
    g_settings.fps_limit = FPS_DEFAULT, g_settings.fps_display = false;
    g_settings.fov = 80, g_settings.hud_edges = true;
    g_settings.sharper_menus = g_settings.sharper_text = 2;  // (small screen: the letters and menus stay crisp)
    LOG("[settings] PC handheld: its own settings, the first time\n");
}

// Video > HDR preset: the whole HDR look, as the mod's presets are. The display peak, game and UI whites are
// included, so a preset restores the display setup too; a default slot stores 0 for them (keep the current setup)
// until hdr_look_init_peak fills them after the ICC read. Slots are clamped so a hand-edited INI cannot break the
// shader.
static void hdr_look_get(int *v) {
    v[0] = g_settings.hdr_tonemapper == 0 ? 0 : 1;
    v[1] = g_settings.hdr_exposure;
    v[2] = g_settings.hdr_highlights;
    v[3] = g_settings.hdr_shadows;
    v[4] = g_settings.hdr_contrast;
    v[5] = g_settings.hdr_saturation;
    v[6] = g_settings.hdr_highlight_saturation;
    v[7] = g_settings.hdr_flare;
    v[8] = g_settings.hdr_hue;
    v[9] = g_settings.hdr_blowout;
    v[10] = g_settings.hdr_sdr_blend;
    v[11] = g_settings.hdr_vanilla_saturation;
    v[12] = g_settings.hdr_bloom;
    v[13] = g_settings.hdr_clamp == 1 ? 1 : 0;
    v[14] = g_settings.hdr_peak_nits;
    v[15] = g_settings.hdr_game_nits;
    v[16] = g_settings.hdr_ui_nits;
    v[17] = g_settings.hdr_gamma;
}

static int hdr_look_clamp(int i, int x) {
    switch (i) {
    case 0: return x ? 1 : 0;
    case 1: return x >= 50 && x <= 200 ? x : 100;
    case 7: return x >= 0 && x <= 100 ? x : 0;
    case 8: return x >= 0 && x <= 100 ? x : 70;
    case 9: return x >= 0 && x <= 100 ? x : 65;
    case 10: return x >= 0 && x <= 60 ? x : 18;
    case 11: return x >= 0 && x <= 100 ? x : 100;
    case 12: return x >= 0 && x <= 200 ? x : 100;
    case 13: return x ? 1 : 0;
    case 14: return x == 0 || (x >= 80 && x <= 10000) ? x : 0;
    case 15: return x == 0 || (x >= 80 && x <= 1000) ? x : 0;
    case 16: return x == 0 || (x >= 80 && x <= 1000) ? x : 0;
    case 17: return x >= 0 && x <= 2 ? x : 0;
    default: return x >= 0 && x <= 100 ? x : 50;
    }
}

// The mod's OnPresetOff: ToneMapType 0, peak/game/UI 203, the grading neutral, hue 100, blowout 0, bloom 100.
// -1 means "leave as it is": the mod's OnPresetOff does not set SDR blend, vanilla saturation or the clamp.
static const int k_hdr_off[18] = {0, 100, 50, 50, 50, 50, 50, 0, 100, 0, -1, -1, 100, -1, 203, 203, 203, 0};

static bool hdr_look_matches(const int *a) {
    int cur[18];
    hdr_look_get(cur);
    for (int i = 0; i < 18; i++) {
        if (a[i] < 0 && (i == 10 || i == 11 || i == 13)) continue;  // (Preset Off leaves these as they are)
        int v = hdr_look_clamp(i, a[i]);
        if (v == 0 && (i == 14 || i == 15 || i == 16)) continue;  // (a default slot: keep the current display setup)
        if (v != cur[i]) return false;
    }
    return true;
}

int hdr_look_current(void) {
    int slot = g_settings.hdr_preset;
    if (slot == 0) return hdr_look_matches(k_hdr_off) ? 0 : 4;
    if (slot >= 1 && slot <= 3 && hdr_look_matches(g_settings.hdr_look[slot - 1])) return slot;
    return 4;  // (a stored slot with different values is Custom, even if another slot happens to match)
}

void hdr_look_apply(int slot) {
    if (slot < 0 || slot > 3) return;
    const int *v = slot == 0 ? k_hdr_off : g_settings.hdr_look[slot - 1];
    g_settings.hdr_tonemapper = hdr_look_clamp(0, v[0]);
    g_settings.hdr_exposure = hdr_look_clamp(1, v[1]);
    g_settings.hdr_highlights = hdr_look_clamp(2, v[2]);
    g_settings.hdr_shadows = hdr_look_clamp(3, v[3]);
    g_settings.hdr_contrast = hdr_look_clamp(4, v[4]);
    g_settings.hdr_saturation = hdr_look_clamp(5, v[5]);
    g_settings.hdr_highlight_saturation = hdr_look_clamp(6, v[6]);
    g_settings.hdr_flare = hdr_look_clamp(7, v[7]);
    g_settings.hdr_hue = hdr_look_clamp(8, v[8]);
    g_settings.hdr_blowout = hdr_look_clamp(9, v[9]);
    if (v[10] >= 0) g_settings.hdr_sdr_blend = hdr_look_clamp(10, v[10]);
    if (v[11] >= 0) g_settings.hdr_vanilla_saturation = hdr_look_clamp(11, v[11]);
    g_settings.hdr_bloom = hdr_look_clamp(12, v[12]);
    if (v[13] >= 0) g_settings.hdr_clamp = hdr_look_clamp(13, v[13]);
    int pv = hdr_look_clamp(14, v[14]);
    int gv = hdr_look_clamp(15, v[15]);
    int uv = hdr_look_clamp(16, v[16]);
    if (pv != 0) g_settings.hdr_peak_nits = pv;
    if (gv != 0) g_settings.hdr_game_nits = gv;
    if (uv != 0) g_settings.hdr_ui_nits = uv;
    g_settings.hdr_gamma = hdr_look_clamp(17, v[17]);
    g_settings.hdr_preset = slot;
}

void hdr_look_store(int slot) {
    if (slot < 1 || slot > 3) return;
    int *v = g_settings.hdr_look[slot - 1];
    hdr_look_get(v);
    // A platform without the ICC read (Linux) may still have the peak at 0 ("unset"): store what the present uses,
    // so the preset restores the same display setup instead of the wildcard.
    if (v[14] < 80) v[14] = 1000;
    if (v[15] < 80) v[15] = 203;
    if (v[16] < 80) v[16] = v[15];
    g_settings.hdr_preset = slot;
}

void hdr_look_init_peak(void) {
    for (int i = 0; i < 3; i++) {
        if (g_settings.hdr_look[i][14] == 0 && g_settings.hdr_peak_nits > 0)
            g_settings.hdr_look[i][14] = g_settings.hdr_peak_nits;
        if (g_settings.hdr_look[i][15] == 0 && g_settings.hdr_game_nits > 0)
            g_settings.hdr_look[i][15] = g_settings.hdr_game_nits;
        if (g_settings.hdr_look[i][16] == 0 && g_settings.hdr_ui_nits > 0)
            g_settings.hdr_look[i][16] = g_settings.hdr_ui_nits;
    }
}

static bool g_loaded;  // (settings_reload: read again)

void settings_reload(void) {
    g_loaded = false;
    settings_load();
}

static void settings_step_9(bool local_key);
static const char *const k_aq_level[AQ_LEVELS] = {"potato", "original_dynamic", "original", "high", "savage"};
static const char *const k_aq_field[AQF_COUNT];
static AqSet aq_seen;  // the settings as last read, saved or set by a preset: what differs at a save is the player's
static AqSet aq_read(void);
static void aq_note_by_hand(void);
// Gameplay > Armor look: an armor's actor name ("Armor_005_Head"), or worn
static void look_set(char out[64], const char *val) {
    snprintf(out, 64, "%s", !strncmp(val, "Armor_", 6) && strlen(val) < 64 && !strpbrk(val, "/\\.") ? val : "");
}

static const char *const k_dlss_preset[DLSS_PRESET_OPT_COUNT] = {"auto", "e", "k"};
static int dlss_preset_of(const char *val) {
    for (int i = 0; i < DLSS_PRESET_OPT_COUNT; i++)
        if (!strcmp(val, k_dlss_preset[i])) return i;
    return DLSS_PRESET_OPT_AUTO;
}

void settings_load(void) {
    if (g_loaded) return;
    g_loaded = true;
    FILE *f = fopen(SETTINGS_FILE, "r");
    if (!f) {
        weather_load_forecast_options();
        handheld_first_setup();
        gyro_startup_overrides();
        pc_controls_env();
        hdr_look_init_peak();
        aq_seen = aq_read();
        return;
    }
    char line[256];
    bool tip_key = false;
    bool rt_local_key = false;
    int version = 1;
    char old_res[16] = "";
    while (fgets(line, sizeof line, f)) {
        char key[64];
        char val[128];
        val[0] = 0;
        if (sscanf(line, " %63[^= ] = %127[^\r\n]", key, val) < 1) continue;
        for (size_t n = strlen(val); n && (val[n - 1] == ' ' || val[n - 1] == '\t'); n--) val[n - 1] = 0;  // (a file
        // edited by hand: Notepad's CRLF line ends and stray spaces would make the names below not match)
        if (!strcmp(key, "fullscreen")) g_settings.fullscreen = atoi(val) != 0;
        else if (!strcmp(key, "fullscreen_mode")) {
            for (int i = 0; i < FSMODE_COUNT; i++)
                if (!strcmp(val, k_fsmode[i])) g_settings.fullscreen_mode = i;
        }
        else if (!strcmp(key, "config_window")) {  // ("default" or WxH, then "maximized")
            int w = 0, h = 0;
            if (sscanf(val, "%dx%d", &w, &h) == 2 && w >= 320 && h >= 200 && w <= 16384 && h <= 16384)
                g_settings.config_w = w, g_settings.config_h = h;
            g_settings.config_max = strstr(val, "maximized") != NULL;
        }
        else if (!strcmp(key, "display")) {  // (auto, or "<n> <name>": the n-th display, named so)
            int n = 0, at = 0;
            g_settings.display = 0, g_settings.display_name[0] = 0;
            if (strcmp(val, "auto") && sscanf(val, "%d %n", &n, &at) >= 1 && n >= 1 && n <= 16) {
                g_settings.display = n;
                snprintf(g_settings.display_name, sizeof g_settings.display_name, "%s", at ? val + at : "");
            }
        }
        else if (!strcmp(key, "gpu")) g_settings.gpu = gpu_index_parse(val);
        else if (!strcmp(key, "volume")) g_settings.volume = (float)atof(val);
        else if (!strcmp(key, "audio_output")) {
            for (int i = 0; i < AUDIO_OUT_COUNT; i++)
                if (!strcmp(val, k_audio_out[i])) g_settings.audio_output = i;
        }
        else if (!strcmp(key, "reverb")) g_settings.reverb = atoi(val) != 0;
        else if (!strcmp(key, "movie_audio")) g_settings.movie_audio = atoi(val) != 0;
        else if (!strcmp(key, "mute_unfocused")) g_settings.mute_unfocused = atoi(val) != 0;
        else if (!strcmp(key, "shrine_sensor_volume")) g_settings.shrine_sensor_volume = atoi(val);
        else if (!strcmp(key, "music_volume")) g_settings.music_volume = atoi(val);
        else if (!strcmp(key, "voice_volume")) g_settings.voice_volume = atoi(val);
        else if (!strcmp(key, "sfx_volume")) g_settings.sfx_volume = atoi(val);
        else if (!strcmp(key, "amiibo_reader")) snprintf(g_settings.amiibo_reader, sizeof g_settings.amiibo_reader, "%s", strcmp(val, "none") ? val : "");
        else if (!strcmp(key, "unlimited_amiibo") || !strcmp(key, "amiibo_random_uid")) g_settings.unlimited_amiibo = atoi(val) != 0;  // (amiibo_random_uid: the option it replaced)
        else if (!strcmp(key, "show_fps")) g_settings.perf_overlay = atoi(val) ? PERF_FPS : PERF_OFF;  // (older files)
        else if (!strcmp(key, "perf_overlay")) g_settings.perf_overlay = !strcmp(val, "full") ? PERF_FULL : !strcmp(val, "fps") ? PERF_FPS : PERF_OFF;
        else if (!strcmp(key, "frame_rate")) {  // (fps / off / display)
            g_settings.fps_display = !strcmp(val, "display");
            if (!g_settings.fps_display) g_settings.fps_limit = !strcmp(val, "off") ? 0 : atoi(val);
        }
        else if (!strcmp(key, "vsync")) {
            for (int i = 0; i < VSYNC_COUNT; i++)
                if (!strcmp(val, k_vsync[i])) g_settings.vsync = i;
        }
        else if (!strcmp(key, "settings_version")) version = atoi(val);
        else if (!strcmp(key, "resolution")) snprintf(old_res, sizeof old_res, "%s", val);  // (version 1)
        else if (!strcmp(key, "upscaler"))  // (metalfx / fsr1: this OS's spatial upscaler; dlss: NGX; fsr3, fsr4: Vulkan,
            // hidden with SAVAGEWIND_FSR3=0: FSR 1 with the same quality mode, nvn/output_scale.c fsr3_upscaler_enabled;
            // xess: libxess.dll, vulkan/xess.h)
            g_settings.upscaler = !strcmp(val, "dlss") ? UPSCALE_DLSS
                                : !strcmp(val, "fsr1") || !strcmp(val, "metalfx") ? UPSCALE_SPATIAL
                                : !strcmp(val, "fsr3") ? (fsr3_upscaler_enabled() ? UPSCALE_FSR3_OR_SPATIAL : UPSCALE_SPATIAL)
                                : !strcmp(val, "fsr4") ? (fsr3_upscaler_enabled() ? UPSCALE_FSR4_OR_SPATIAL : UPSCALE_SPATIAL)
                                : !strcmp(val, "xess") ? UPSCALE_XESS_OR_SPATIAL
                                                       : UPSCALE_OFF;
        else if (!strcmp(key, "upscaler_quality")) {
            for (int i = 0; i < UPQ_COUNT; i++)
                if (!strcmp(val, k_quality[i])) g_settings.upscale_quality = i;
        }
        else if (!strcmp(key, "dlss_preset")) {
            g_settings.dlss_preset = dlss_preset_of(val);
        }
        else if (!strcmp(key, "window_size")) {  // (WxH in pixels, or default)
            int w = 0, h = 0;
            if (sscanf(val, "%dx%d", &w, &h) == 2 && w >= 320 && h >= 200 && w <= 16384 && h <= 16384)
                g_settings.window_w = w, g_settings.window_h = h;
        }
        else if (!strcmp(key, "antialias"))  // ("fxaa": SMAA now; "taa": Vulkan only)
            g_settings.antialias = !strcmp(val, "off") ? AA_OFF : !strcmp(val, "taa") ? AA_TAA_OR_SMAA : AA_SMAA;
        else if (!strcmp(key, "render_scale")) {  // (percent: 50, 75, 100, 125, 150, 200)
            int p = atoi(val);
            g_settings.render_scale = p >= 200 ? RSCALE_200 : p >= 150 ? RSCALE_150 : p >= 125 ? RSCALE_125
                                    : p >= 100 ? RSCALE_100 : p >= 75 ? RSCALE_75 : RSCALE_50;
        }
        else if (!strcmp(key, "anisotropy")) {  // (game, 2x .. 16x)
            int a = atoi(val);
            g_settings.anisotropy = a >= 16 ? 4 : a >= 8 ? 3 : a >= 4 ? 2 : a >= 2 ? 1 : 0;
        }
        else if (!strcmp(key, "texture_lod_bias")) {
            for (int i = 0; i < TEX_LOD_COUNT; i++)
                if (!strcmp(val, k_tex_lod_bias[i])) g_settings.tex_lod_bias = i;
        }
        else if (!strcmp(key, "game_fxaa")) g_settings.game_fxaa = atoi(val) != 0;
        else if (!strcmp(key, "wet_fix")) g_settings.wet_fix = atoi(val) != 0;
        else if (!strcmp(key, "rt")) g_settings.rt = atoi(val) != 0;
        else if (!strcmp(key, "rt_shadows")) g_settings.rt_shadows = atoi(val) != 0;
        else if (!strcmp(key, "rt_reflections")) g_settings.rt_reflections = atoi(val) != 0;
        else if (!strcmp(key, "rt_offscreen")) g_settings.rt_offscreen = atoi(val) != 0;
        else if (!strcmp(key, "rt_samples")) { int x = atoi(val); g_settings.rt_samples = x < 0 ? 0 : x > 3 ? 3 : x; }
        else if (!strcmp(key, "rt_distance")) { int x = atoi(val); g_settings.rt_distance = x < 0 ? 0 : x > 2 ? 2 : x; }
        else if (!strcmp(key, "rt_opaque")) g_settings.rt_opaque = atoi(val) != 0;
        else if (!strcmp(key, "rt_resolution")) g_settings.rt_resolution = atoi(val) == 1;
        else if (!strcmp(key, "rt_indirect")) g_settings.rt_indirect = atoi(val) != 0;
        else if (!strcmp(key, "rt_local")) g_settings.rt_local = atoi(val) != 0, rt_local_key = true;
        else if (!strcmp(key, "rt_ao")) g_settings.rt_ao = atoi(val) != 0;
        else if (!strcmp(key, "stars")) {
            static const char *const names[STARS_COUNT] = {"original", "bright", "brighter", "brightest"};
            for (int i = 0; i < STARS_COUNT; i++)
                if (!strcmp(val, names[i])) g_settings.stars = i;
        }
        else if (!strcmp(key, "frame_generation"))  // (0 off, 1 AMD FSR 3, 2 NVIDIA DLSS; or their names)
            g_settings.frame_gen = !strcmp(val, "dlss") || atoi(val) == FG_DLSS ? FG_DLSS
                                 : !strcmp(val, "fsr3") || atoi(val) == FG_FSR3 ? FG_FSR3 : FG_OFF;
        else if (!strcmp(key, "frame_generation_multiplier")) {  // (2, 3 or 4)
            int x = atoi(val);
            g_settings.frame_gen_mult = x < FG_MULT_MIN ? FG_MULT_MIN : x > FG_MULT_MAX ? FG_MULT_MAX : x;
        }
        else if (!strcmp(key, "frame_generation_base_fps")) {  // (0/auto, or 30..240)
            int x = atoi(val);
            g_settings.fg_base_fps = (!strcmp(val, "auto") || x <= 0) ? 0 : x < 30 ? 30 : x > 240 ? 240 : x;
        }
        else if (!strcmp(key, "reflex")) {  // (0 off, 1 on, 2 on + boost)
            int x = atoi(val);
            g_settings.reflex = x > REFLEX_OFF && x < REFLEX_COUNT ? x : REFLEX_OFF;
        }
        else if (!strcmp(key, "sharpening")) {  // (percent, in steps of 10)
            int p = atoi(val);
            g_settings.sharpening = p < 0 ? 0 : p > 100 ? 10 : (p + 5) / 10;
        }
        else if (!strcmp(key, "rumble")) g_settings.rumble = atoi(val) != 0;
        else if (!strcmp(key, "dualsense_haptics")) g_settings.dualsense_haptics = atoi(val) != 0;
        else if (!strcmp(key, "dualsense_speaker_mode")) {
            bool matched = false;
            for (int i = 0; i < DS_SPEAKER_COUNT; i++)
                if (!strcmp(val, k_ds_speaker[i])) { g_settings.dualsense_speaker_mode = i; matched = true; break; }
            if (!matched) {
                int v = atoi(val);
                g_settings.dualsense_speaker_mode = v >= 0 && v < DS_SPEAKER_COUNT ? v : DS_SPEAKER_OFF;
            }
        }
        else if (!strcmp(key, "dualsense_speaker_volume")) g_settings.dualsense_speaker_volume = atoi(val);
        else if (!strcmp(key, "dualsense_speaker_main")) g_settings.dualsense_speaker_main = atoi(val);
        else if (!strcmp(key, "adaptive_triggers")) g_settings.adaptive_triggers = atoi(val) != 0;
        else if (!strcmp(key, "dualsense_lightbar")) g_settings.dualsense_lightbar = atoi(val) != 0;
        else if (!strcmp(key, "rumble_strength")) g_settings.rumble_strength = atoi(val);
        else if (!strcmp(key, "freecam_sticks")) g_settings.freecam_sticks = atoi(val) != 0;
        else if (!strcmp(key, "guide_menu_button")) g_settings.guide_menu_button = atoi(val) != 0;
        else if (!strcmp(key, "pause_on_pad_loss")) g_settings.pause_on_pad_loss = atoi(val) != 0;
        else if (!strcmp(key, "controller_unfocused")) g_settings.controller_unfocused = atoi(val) != 0;
        else if (!strcmp(key, "disable_keyboard")) {  // (until 0.7.3; no file with it has input_source)
            if (atoi(val)) g_settings.input_source = INPUT_SOURCE_PAD_MOUSE;
        }
        else if (!strcmp(key, "input_source")) {
            for (int i = 0; i < INPUT_SOURCE_COUNT; i++)
                if (!strcmp(val, g_input_source_keys[i])) g_settings.input_source = i;
        }
        else if (!strcmp(key, "quick_replace")) {
            bool on = atoi(val) != 0;
            g_settings.quick_replace_chests = on;
            g_settings.quick_replace_ground = on;
        }
        else if (!strcmp(key, "quick_replace_chests")) g_settings.quick_replace_chests = atoi(val) != 0;
        else if (!strcmp(key, "equip_armor_sets")) g_settings.equip_armor_sets = atoi(val) != 0;
        else if (!strcmp(key, "quick_replace_ground")) g_settings.quick_replace_ground = atoi(val) != 0;
        else if (!strcmp(key, "day_cycle_length")) {
            char *end;
            long length = strtol(val, &end, 10);
            g_settings.day_cycle_length = !*end && length >= DAY_CYCLE_DEFAULT && length <= DAY_CYCLE_MAX
                ? (int)length : DAY_CYCLE_DEFAULT;
        }
        else if (!strcmp(key, "rain_frequency"))
            g_settings.rain_frequency = forecast_option(val, k_forecast_frequency, FORECAST_FREQUENCY_COUNT);
        else if (!strcmp(key, "storm_frequency"))
            g_settings.storm_frequency = forecast_option(val, k_forecast_frequency, FORECAST_FREQUENCY_COUNT);
        else if (!strcmp(key, "rain_intensity"))
            g_settings.rain_intensity = forecast_option(val, k_rain_intensity, RAIN_INTENSITY_COUNT);
        else if (!strcmp(key, "show_durability")) g_settings.show_durability = atoi(val) != 0;
        else if (!strcmp(key, "quick_drop")) g_settings.quick_drop = atoi(val) != 0;
        else if (!strcmp(key, "tilinkbeats_fm")) g_settings.tilinkbeats_fm = atoi(val) != 0;
        else if (!strcmp(key, "tilinkbeats_files")) g_settings.tilinkbeats_files = atoi(val) != 0;
        else if (!strcmp(key, "tilinkbeats_ytm")) g_settings.tilinkbeats_ytm = atoi(val) != 0;
        else if (!strcmp(key, "tilinkbeats_list")) g_settings.tilinkbeats_list = atoi(val) != 0;
        else if (!strcmp(key, "tilinkbeats_playlist"))
            snprintf(g_settings.tilinkbeats_playlist, sizeof g_settings.tilinkbeats_playlist, "%s", strcmp(val, "none") ? val : "");
        else if (!strcmp(key, "tilinkbeats_on_foot")) g_settings.tilinkbeats_on_foot = atoi(val) != 0;
        else if (!strcmp(key, "tilinkbeats_volume")) g_settings.tilinkbeats_volume = atoi(val);
        else if (!strcmp(key, "champion_staged_recharge")) g_settings.champion_staged_recharge = atoi(val) != 0;
        else if (!strcmp(key, "quick_sort")) g_settings.quick_sort = atoi(val) != 0;
        else if (!strcmp(key, "discord_rpc")) g_settings.discord_rpc = atoi(val) != 0;
        else if (!strcmp(key, "discord_app_id"))
            snprintf(g_settings.discord_app_id, sizeof g_settings.discord_app_id, "%s",
                     strcmp(val, "default") && strcmp(val, "none") ? val : "");
        else if (!strcmp(key, "compendium_default_pictures")) g_settings.compendium_default_pictures = atoi(val) != 0;
        else if (!strcmp(key, "album_hq_export")) g_settings.album_hq_export = atoi(val) != 0;
        else if (!strcmp(key, "achievements")) g_settings.achievements = atoi(val) != 0;
        else if (!strcmp(key, "ach_popup_style")) {
            g_settings.ach_popup_style = ACH_POPUP_CLASSIC;
            for (int i = 0; i < ACH_POPUP_COUNT; i++)
                if (!strcmp(val, g_ach_popup_keys[i])) g_settings.ach_popup_style = i;
        }
        else if (!strcmp(key, "ach_progress_popups")) g_settings.ach_progress_popups = atoi(val) != 0;
        else if (!strcmp(key, "manual_reward_claim")) g_settings.manual_reward_claim = atoi(val) != 0;
        else if (!strcmp(key, "achievement_rewards")) g_settings.achievement_rewards = atoi(val) != 0;
        else if (!strcmp(key, "autosave_achievements")) g_settings.autosave_achievements = atoi(val) != 0;
        else if (!strcmp(key, "ach_report")) g_settings.ach_report = atoi(val) != 0;
        else if (!strcmp(key, "ach_pause_on_cheats")) g_settings.ach_pause_on_cheats = atoi(val) != 0;
        else if (!strcmp(key, "camera_keep_stealth")) g_settings.camera_keep_stealth = atoi(val) != 0;
        else if (!strcmp(key, "dpad_move")) g_settings.dpad_move = atoi(val) != 0;
        else if (!strcmp(key, "menu_wrap")) g_settings.menu_wrap = atoi(val) != 0;
        else if (!strcmp(key, "menu_xbox_ab")) g_settings.menu_xbox_ab = atoi(val) != 0;
        else if (!strcmp(key, "game_menu_swap_ab")) g_settings.game_menu_swap_ab = atoi(val) != 0;
        else if (!strcmp(key, "prompts_follow")) g_settings.prompts_follow = atoi(val) != 0;
        else if (!strcmp(key, "left_stick_deadzone")) g_settings.stick_deadzone[0] = (float)atof(val) / 100;  // (percent)
        else if (!strcmp(key, "right_stick_deadzone")) g_settings.stick_deadzone[1] = (float)atof(val) / 100;
        else if (!strcmp(key, "rstick_rotation")) {
            bool matched = false;
            for (int i = 0; i < RSTICK_ROT_COUNT; i++)
                if (!strcmp(val, k_rstick_rot[i])) { g_settings.rstick_rotation = i; matched = true; break; }
            if (!matched) {
                int v = atoi(val);
                if (v >= 0 && v < RSTICK_ROT_COUNT) g_settings.rstick_rotation = v;
            }
        }
        else if (!strcmp(key, "menu_stick_debounce")) g_settings.menu_stick_debounce = atoi(val) != 0;
        else if (!strcmp(key, "mouse_bow")) g_settings.pc_bow = atoi(val) != 0;
        else if (!strcmp(key, "mouse_camera")) g_settings.mouse_camera = atoi(val) != 0;
        else if (!strcmp(key, "pc_cursor")) g_settings.pc_cursor = atoi(val) != 0;
        else if (!strcmp(key, "custom_cursor")) g_settings.custom_cursor = atoi(val) != 0;
        else if (!strcmp(key, "mouse_sensitivity")) g_settings.mouse_sens = (float)atof(val);
        else if (!strcmp(key, "mouse_vertical_sensitivity")) g_settings.mouse_sens_y = (float)atof(val);
        else if (!strcmp(key, "mouse_invert_y")) g_settings.mouse_invert_y = atoi(val) != 0;
        else if (!strcmp(key, "pc_gyro")) g_settings.pc_gyro = atoi(val) != 0;
        else if (!strcmp(key, "gyro_scene")) g_settings.gyro_scene = atoi(val) != 0;
        else if (!strcmp(key, "motion_sensitivity")) g_settings.motion_sens = (float)atof(val);
        else if (!strcmp(key, "motion_vertical_sensitivity")) g_settings.motion_sens_y = (float)atof(val);
        else if (!strcmp(key, "motion_lean")) g_settings.motion_lean = atoi(val) != 0;
        else if (!strcmp(key, "motion_source")) {
            for (int i = 0; i < MOTION_SOURCE_COUNT; i++)
                if (!strcmp(val, g_motion_source_keys[i])) g_settings.motion_source = i;
        }
        else if (!strcmp(key, "motion_dsu_axes")) snprintf(g_settings.motion_dsu_axes, sizeof g_settings.motion_dsu_axes, "%s", val);
        else if (!strcmp(key, "motion_invert")) {  // (off, up_down, left_right, both)
            g_settings.motion_invert = !strcmp(val, "both") ? MOTION_INVERT_UD | MOTION_INVERT_LR :
                                       !strcmp(val, "up_down") ? MOTION_INVERT_UD :
                                       !strcmp(val, "left_right") ? MOTION_INVERT_LR : 0;
        }
        else if (!strcmp(key, "shrine_stick_sensitivity")) g_settings.shrine_stick_sens = (float)atof(val);
        else if (!strcmp(key, "shrine_stick_invert")) {  // (as motion_invert)
            g_settings.shrine_stick_invert = !strcmp(val, "both") ? MOTION_INVERT_UD | MOTION_INVERT_LR :
                                             !strcmp(val, "up_down") ? MOTION_INVERT_UD :
                                             !strcmp(val, "left_right") ? MOTION_INVERT_LR : 0;
        }
        else if (!strcmp(key, "button_icons")) {
            for (int i = 0; i < ICONS_COUNT; i++)
                if (!strcmp(val, k_icons[i])) g_settings.button_icons = i;
        }
        else if (!strcmp(key, "button_layout")) {
            for (int i = 0; i < BUTTON_LAYOUT_COUNT; i++)
                if (!strcmp(val, k_button_layout[i])) g_settings.button_layout = i;
        }
        else if (!strcmp(key, "async_shaders")) g_settings.async_shaders = atoi(val) != 0;
        else if (!strcmp(key, "precompile_shaders")) g_settings.precompile_shaders = atoi(val) != 0;
        else if (!strcmp(key, "dlss_download")) g_settings.dlss_download = atoi(val) != 0;
        else if (!strcmp(key, "xess_download")) g_settings.xess_download = atoi(val) != 0;
        else if (!strcmp(key, "start_in_config")) g_settings.start_in_config = atoi(val) != 0;
        else if (!strcmp(key, "start_picture")) {
            int v = atoi(val);
            g_settings.start_picture = v >= 0 && v < START_PICTURE_COUNT ? v : START_PICTURE_SCREENSHOT;
        } else if (!strcmp(key, "boot_picture")) g_settings.boot_picture = atoi(val) != 0;
        else if (!strcmp(key, "check_updates")) g_settings.check_updates = atoi(val) != 0;
        else if (!strcmp(key, "update_channel"))  // (auto: the build's own; stable; nightly)
            g_settings.update_channel = !strcmp(val, "stable") ? 1 : !strcmp(val, "nightly") ? 2 : 0;
        else if (!strcmp(key, "companion_apps")) g_settings.companion_apps = atoi(val) != 0;
        else if (!strcmp(key, "swmm_mods")) g_settings.swmm_mods = atoi(val) != 0;
        else if (!strcmp(key, "wide_view")) g_settings.wide_view = atoi(val) != 0;
        else if (!strcmp(key, "hud_edges")) g_settings.hud_edges = atoi(val) != 0;
        else if (!strcmp(key, "cutscenes_16_9")) g_settings.cutscenes_16_9 = atoi(val) != 0;
        else if (!strcmp(key, "hdr")) {
            for (int i = 0; i < HDR_COUNT; i++)
                if (!strcmp(val, k_hdr[i])) g_settings.hdr = i;
        }
        else if (!strcmp(key, "sparse_heap")) {
            for (int i = 0; i < SPARSE_HEAP_COUNT; i++)
                if (!strcmp(val, k_sparse_heap[i])) g_settings.sparse_heap = i;
        }
        else if (!strcmp(key, "scene_copies")) {
            for (int i = 0; i < SCENE_COPIES_COUNT; i++)
                if (!strcmp(val, k_scene_copies[i])) g_settings.scene_copies = i;
        }
        else if (!strcmp(key, "hdr_paper_white")) {  // (nits; 0: Windows' SDR content brightness)
            int n = atoi(val);
            g_settings.hdr_white = n >= 80 && n <= 1000 ? n : 0;
        }
        else if (!strcmp(key, "hdr_peak_nits")) {  // (0: not set yet; the first start reads the ICC peak)
            int n = atoi(val);
            g_settings.hdr_peak_nits = n == 0 || (n >= 80 && n <= 10000) ? n : 0;
        }
        else if (!strcmp(key, "hdr_game_nits")) {
            int n = atoi(val);
            g_settings.hdr_game_nits = n >= 80 && n <= 1000 ? n : 203;
        }
        else if (!strcmp(key, "hdr_ui_nits")) {
            int n = atoi(val);
            g_settings.hdr_ui_nits = n >= 80 && n <= 1000 ? n : 0;
        }
        else if (!strcmp(key, "hdr_hue")) {  // (highlight hue/purity transfer, percent)
            int n = atoi(val);
            g_settings.hdr_hue = n >= 0 && n <= 100 ? n : 70;
        }
        else if (!strcmp(key, "hdr_blowout")) {  // (SDR highlight desaturation/purity, percent)
            int n = atoi(val);
            g_settings.hdr_blowout = n >= 0 && n <= 100 ? n : 65;
        }
        else if (!strcmp(key, "hdr_sdr_blend")) {  // (extended-curve pivot, percent)
            int n = atoi(val);
            g_settings.hdr_sdr_blend = n >= 0 && n <= 60 ? n : 18;
        }
        else if (!strcmp(key, "hdr_vanilla_saturation")) {  // (the game's saturation grade, percent)
            int n = atoi(val);
            g_settings.hdr_vanilla_saturation = n >= 0 && n <= 100 ? n : 100;
        }
        else if (!strcmp(key, "hdr_bloom")) {  // (HDR bloom strength, percent)
            int n = atoi(val);
            g_settings.hdr_bloom = n >= 0 && n <= 200 ? n : 100;
        }
        else if (!strcmp(key, "hdr_clamp")) {  // (0: BT.709, 1: BT.2020)
            int n = atoi(val);
            g_settings.hdr_clamp = n == 1 ? 1 : 0;
        }
        else if (!strcmp(key, "hdr_tonemapper")) {  // (0: Vanilla, 1: RenoDX PsychoV)
            int n = atoi(val);
            g_settings.hdr_tonemapper = n == 0 ? 0 : 1;
        }
        else if (!strcmp(key, "hdr_exposure")) {  // (percent)
            int n = atoi(val);
            g_settings.hdr_exposure = n >= 50 && n <= 200 ? n : 100;
        }
        else if (!strcmp(key, "hdr_highlights")) {  // (0..100)
            int n = atoi(val);
            g_settings.hdr_highlights = n >= 0 && n <= 100 ? n : 50;
        }
        else if (!strcmp(key, "hdr_shadows")) {
            int n = atoi(val);
            g_settings.hdr_shadows = n >= 0 && n <= 100 ? n : 50;
        }
        else if (!strcmp(key, "hdr_contrast")) {
            int n = atoi(val);
            g_settings.hdr_contrast = n >= 0 && n <= 100 ? n : 50;
        }
        else if (!strcmp(key, "hdr_saturation")) {
            int n = atoi(val);
            g_settings.hdr_saturation = n >= 0 && n <= 100 ? n : 50;
        }
        else if (!strcmp(key, "hdr_highlight_saturation")) {
            int n = atoi(val);
            g_settings.hdr_highlight_saturation = n >= 0 && n <= 100 ? n : 50;
        }
        else if (!strcmp(key, "hdr_flare")) {
            int n = atoi(val);
            g_settings.hdr_flare = n >= 0 && n <= 100 ? n : 0;
        }
        else if (!strcmp(key, "hdr_gamma")) {  // (0: none, 1: sRGB, 2: gamma 2.4)
            int n = atoi(val);
            g_settings.hdr_gamma = n >= 0 && n <= 2 ? n : 0;
        }
        else if (!strcmp(key, "hdr_preset")) {  // (1..3; 0: Custom)
            int n = atoi(val);
            g_settings.hdr_preset = n >= 1 && n <= 3 ? n : 0;
        }
        else if (!strncmp(key, "hdr_look", 8) && key[8] >= '1' && key[8] <= '3' && key[9] == 0) {
            int v[18] = {0};
            int n = sscanf(val, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d",
                           &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8],
                           &v[9], &v[10], &v[11], &v[12], &v[13], &v[14], &v[15], &v[16], &v[17]);
            // (14 values: the pre-gamma/custom-peak format; the rest stay 0 = keep the current display setup)
            if (n == 18 || n == 14) memcpy(g_settings.hdr_look[key[8] - '1'], v, sizeof v);
        }
        else if (!strcmp(key, "hdr_clip_nits")) {  // (legacy: ignored; the final cap is hdr_peak_nits)
            int n = atoi(val);
            g_settings.hdr_clip_nits = n == 0 || (n >= 80 && n <= 10000) ? n : 0;
        }
        else if (!strcmp(key, "field_of_view")) g_settings.fov = atoi(val);  // (percent)
        else if (!strcmp(key, "hud_size")) g_settings.hud_size = atoi(val);  // (percent)
        else if (!strcmp(key, "text_size")) g_settings.text_size = atoi(val);  // (percent)
        else if (!strcmp(key, "dynamic_hud")) g_settings.dynamic_hud = atoi(val) != 0;
        else if (!strcmp(key, "hud_hide_hearts")) g_settings.hud_hide_hearts = atoi(val) != 0;
        else if (!strcmp(key, "hud_hide_stamina")) g_settings.hud_hide_stamina = atoi(val) != 0;
        else if (!strcmp(key, "hud_hide_abilities")) g_settings.hud_hide_abilities = atoi(val) != 0;
        else if (!strcmp(key, "hud_hide_minimap")) g_settings.hud_hide_minimap = atoi(val) != 0;
        else if (!strcmp(key, "hud_hide_sensors")) g_settings.hud_hide_sensors = atoi(val) != 0;
        else if (!strcmp(key, "hud_hide_enemy_bars")) g_settings.hud_hide_enemy_bars = atoi(val) != 0;
        else if (!strcmp(key, "hud_hide_awareness")) g_settings.hud_hide_awareness = atoi(val) != 0;
        else if (!strcmp(key, "enemy_hp_numbers")) g_settings.enemy_hp_numbers = atoi(val) != 0;
        else if (!strcmp(key, "hud_hide_prompts")) g_settings.hud_hide_prompts = atoi(val) != 0;
        else if (!strcmp(key, "hud_hide_master_mode")) g_settings.hud_hide_master_mode = atoi(val) != 0;
        else if (!strcmp(key, "transparent_gfx_menu")) g_settings.transparent_gfx_menu = atoi(val) != 0;
        else if (!strcmp(key, "menu_speed")) g_settings.menu_speed = atoi(val);  // (percent)
        else if (!strcmp(key, "handheld_setup")) g_settings.handheld_setup = atoi(val) != 0;
        else if (!strcmp(key, "draw_distance")) {
            for (int i = 0; i < DRAWDIST_COUNT; i++)
                if (!strcmp(val, k_drawdist[i])) g_settings.draw_distance = i;
        }
        else if (!strcmp(key, "no_weapon_wear")) g_settings.no_weapon_wear = atoi(val) != 0;
        else if (!strcmp(key, "weapon_wear")) g_settings.weapon_wear = atoi(val);  // (percent)
        else if (!strcmp(key, "infinite_arrows")) g_settings.infinite_arrows = atoi(val) != 0;
        else if (!strcmp(key, "save_backups")) g_settings.save_backups = atoi(val) != 0;
        else if (!strcmp(key, "retain_manual_saves")) g_settings.retain_manual_saves = atoi(val) != 0;
        else if (!strcmp(key, "native_save_history")) g_settings.native_save_history = atoi(val) != 0;
        else if (!strcmp(key, "game_files_dir")) snprintf(g_settings.game_files_dir, sizeof g_settings.game_files_dir, "%s", strcmp(val, "default") ? val : "");
        else if (!strcmp(key, "wrapper_cmd"))
            snprintf(g_settings.wrapper_cmd, sizeof g_settings.wrapper_cmd, "%s",
                     strcmp(val, "none") && strcmp(val, "default") ? val : "");
        else if (!strcmp(key, "save_dir")) snprintf(g_settings.save_dir, sizeof g_settings.save_dir, "%s", strcmp(val, "default") ? val : "");
        else if (!strcmp(key, "stick_camera_speed")) g_settings.stick_cam_on = atoi(val) != 0;
        else if (!strcmp(key, "stick_camera_x")) g_settings.stick_cam_x = atoi(val);  // (percent)
        else if (!strcmp(key, "stick_camera_y")) g_settings.stick_cam_y = atoi(val);  // (percent)
        else if (!strcmp(key, "start_at_continue")) g_settings.auto_continue = atoi(val) != 0;
        else if (!strcmp(key, "auto_level")) {
            for (int i = 0; i < AQ_LEVELS; i++)
                if (!strcmp(val, k_aq_level[i])) g_settings.auto_level = i;
        }
        else if (!strcmp(key, "set_by_hand")) {  // (a line for each)
            for (int i = 0; i < AQF_COUNT; i++)
                if (!strcmp(val, k_aq_field[i])) g_settings.by_hand |= AQF_BIT(i);
        }
        else if (!strcmp(key, "loading_time")) { const int t = atoi(val); g_settings.loading_time = t < 0 ? 0 : t > 15 ? 15 : t; }
        else if (!strcmp(key, "game_over_continue")) g_settings.game_over_continue = atoi(val) != 0;
        else if (!strcmp(key, "more_armor")) g_settings.more_armor = atoi(val) != 0;
        else if (!strcmp(key, "text_speed")) {
            for (int i = 0; i < TEXT_SPEED_COUNT; i++)
                if (!strcmp(val, k_text_speed[i])) g_settings.text_speed = i;
        }
        else if (!strcmp(key, "infinite_stamina")) g_settings.infinite_stamina = atoi(val) != 0;
        else if (!strcmp(key, "stamina_drain")) g_settings.stamina_drain = atoi(val);  // (percent)
        else if (!strcmp(key, "infinite_rupees")) g_settings.infinite_rupees = atoi(val) != 0;
        else if (!strcmp(key, "item_multiplier")) g_settings.item_multiplier = atoi(val);
        else if (!strcmp(key, "free_sprint")) g_settings.free_sprint = atoi(val) != 0;
        else if (!strcmp(key, "map_atlas")) g_settings.map_atlas = atoi(val) != 0;
        else if (!strcmp(key, "map_atlas_all")) g_settings.map_atlas_all = atoi(val) != 0;
        else if (!strcmp(key, "map_atlas_off")) g_settings.map_atlas_off = (unsigned)atoi(val) & 0xff;
        else if (!strcmp(key, "map_atlas_left")) g_settings.map_atlas_left = atoi(val) != 0;
        else if (!strcmp(key, "map_pins")) g_settings.map_pins = atoi(val) == 1 || atoi(val) == 2 ? atoi(val) : 0;
        else if (!strcmp(key, "more_stamps")) g_settings.more_stamps = atoi(val) != 0;
        else if (!strcmp(key, "show_all_places")) g_settings.show_all_places = atoi(val) != 0;
        else if (!strcmp(key, "map_clear_rate")) g_settings.map_clear_rate = atoi(val) != 0;
        else if (!strcmp(key, "skip_travel_anim")) g_settings.skip_travel_anim = atoi(val) != 0;
        else if (!strcmp(key, "no_enemy_regen")) g_settings.no_enemy_regen = atoi(val) != 0;
        else if (!strcmp(key, "cook_great_success")) g_settings.cook_great_success = atoi(val) != 0;
        else if (!strcmp(key, "cycle_on_water")) g_settings.cycle_on_water = atoi(val) != 0;
        else if (!strcmp(key, "improved_horse")) g_settings.improved_horse = atoi(val) != 0;
        else if (!strcmp(key, "collectibles_map")) {
            bool on = atoi(val) != 0;
            g_settings.collectibles_map_koroks = on;
            g_settings.collectibles_map_shrines = on;
        }
        else if (!strcmp(key, "collectibles_map_koroks")) g_settings.collectibles_map_koroks = atoi(val) != 0;
        else if (!strcmp(key, "collectibles_map_shrines")) g_settings.collectibles_map_shrines = atoi(val) != 0;
        else if (!strcmp(key, "collectibles_map_bosses")) g_settings.collectibles_map_bosses = atoi(val) != 0;
        else if (!strcmp(key, "collectibles_map_chests")) g_settings.collectibles_map_chests = atoi(val) != 0;
        else if (!strcmp(key, "weather")) {
            g_settings.weather = 0;
            for (int i = 0; i < WEATHER_COUNT; i++)
                if (!strcmp(val, g_weather_keys[i])) g_settings.weather = i;
        }
        else if (!strcmp(key, "colour_vision")) {
            g_settings.colour_vision = 0;
            for (int i = 0; i < COLOUR_VISION_COUNT; i++)
                if (!strcmp(val, g_colour_vision_keys[i])) g_settings.colour_vision = i;
        }
        else if (!strcmp(key, "different_files")) g_settings.different_files = (unsigned)strtoul(val, NULL, 10);
        else if (!strcmp(key, "game_options_first")) g_settings.game_options_first = (unsigned)strtoul(val, NULL, 10);
        else if (!strcmp(key, "look_head")) look_set(g_settings.look_head, val);
        else if (!strcmp(key, "look_upper")) look_set(g_settings.look_upper, val);
        else if (!strcmp(key, "look_lower")) look_set(g_settings.look_lower, val);
        else if (!strcmp(key, "crt_screen")) {  // (the option before the other filters)
            if (!strcmp(val, "flat") || !strcmp(val, "curved")) {
                g_settings.screen_filter = FILTER_CRT;
                g_settings.screen_filter_curve = !strcmp(val, "curved") ? 50 : 0;
            }
        }
        else if (!strcmp(key, "screen_filter")) {
            g_settings.screen_filter = FILTER_OFF;
            for (int i = 0; i < FILTER_COUNT; i++)
                if (!strcmp(val, g_filter_keys[i])) g_settings.screen_filter = i;
        }
        else if (!strcmp(key, "screen_filter_strength")) g_settings.screen_filter_strength = atoi(val);
        else if (!strcmp(key, "outline_enemies")) g_settings.outline_enemies = (unsigned)atoi(val) < OUTLINE_COLOURS ? atoi(val) : 0;
        else if (!strcmp(key, "outline_items")) g_settings.outline_items = (unsigned)atoi(val) < OUTLINE_COLOURS ? atoi(val) : 0;
        else if (!strcmp(key, "outline_width")) g_settings.outline_width = atoi(val) < 1 ? 1 : atoi(val) > 8 ? 8 : atoi(val);
        else if (!strcmp(key, "screen_filter_size")) g_settings.screen_filter_size = atoi(val);
        else if (!strcmp(key, "screen_filter_curve")) g_settings.screen_filter_curve = atoi(val);
        else if (!strcmp(key, "screen_filter_hud")) g_settings.screen_filter_hud = !strcmp(val, "on") ? 1 : !strcmp(val, "off") ? 2 : 0;
        else if (!strcmp(key, "colour_vision_strength")) g_settings.colour_vision_strength = atoi(val);  // (percent)
        else if (!strcmp(key, "god_mode")) g_settings.god_mode = atoi(val) != 0;
        else if (!strcmp(key, "health_regen")) g_settings.health_regen = atoi(val) != 0;
        else if (!strcmp(key, "show_health")) g_settings.show_health = atoi(val) != 0;
        else if (!strcmp(key, "sensor_plus_early")) g_settings.sensor_plus_early = atoi(val) != 0;
        else if (!strcmp(key, "sensor_shrines_too")) g_settings.sensor_shrines_too = atoi(val) != 0;
        else if (!strcmp(key, "korok_sensor")) g_settings.korok_sensor = atoi(val) != 0;
        else if (!strcmp(key, "no_fall_damage")) g_settings.no_fall_damage = atoi(val) != 0;
        else if (!strcmp(key, "game_speed")) {
            int v = atoi(val);
            g_settings.game_speed = v < 50 ? 50 : v > 200 ? 200 : v;
        }
        else if (!strcmp(key, "one_hit_kill")) g_settings.one_hit_kill = atoi(val) != 0;
        else if (!strcmp(key, "silent_link")) g_settings.silent_link = atoi(val) != 0;
        else if (!strcmp(key, "hero_soul_wind")) g_settings.hero_soul_wind = atoi(val) != 0;
        else if (!strcmp(key, "hero_soul_electric")) g_settings.hero_soul_electric = atoi(val) != 0;
        else if (!strcmp(key, "hero_soul_fire")) g_settings.hero_soul_fire = atoi(val) != 0;
        else if (!strcmp(key, "hero_soul_water")) g_settings.hero_soul_water = atoi(val) != 0;
        else if (!strcmp(key, "rune_no_cd")) g_settings.rune_no_cd = atoi(val) != 0;
        else if (!strcmp(key, "blss")) g_settings.blss = atoi(val) != 0;
        else if (!strcmp(key, "champion_no_cd")) g_settings.champion_no_cd = atoi(val) != 0;
        else if (!strcmp(key, "no_bullet_time")) g_settings.no_bullet_time = atoi(val) != 0;
        else if (!strcmp(key, "skip_cutscenes")) g_settings.skip_cutscenes = atoi(val) != 0;
        else if (!strcmp(key, "no_rain_slip")) g_settings.no_rain_slip = atoi(val) != 0;
        else if (!strcmp(key, "enemies_chase_far")) g_settings.enemies_chase_far = atoi(val) != 0;
        else if (!strcmp(key, "horse_call_anywhere")) g_settings.horse_call_anywhere = atoi(val) != 0;
        else if (!strcmp(key, "cryonis_blocks")) g_settings.cryonis_blocks = atoi(val);
        else if (!strcmp(key, "climb_speed")) g_settings.climb_speed = atoi(val);
        else if (!strcmp(key, "swim_speed")) g_settings.swim_speed = atoi(val);
        else if (!strcmp(key, "run_speed")) g_settings.run_speed = atoi(val);
        else if (!strcmp(key, "sprint_speed")) g_settings.sprint_speed = atoi(val);
        else if (!strcmp(key, "resist_heat")) g_settings.resist_heat = atoi(val) != 0;
        else if (!strcmp(key, "resist_cold")) g_settings.resist_cold = atoi(val) != 0;
        else if (!strcmp(key, "resist_fire")) g_settings.resist_fire = atoi(val) != 0;
        else if (!strcmp(key, "resist_ice")) g_settings.resist_ice = atoi(val) != 0;
        else if (!strcmp(key, "resist_shock")) g_settings.resist_shock = atoi(val) != 0;
        else if (!strcmp(key, "damage_taken")) g_settings.damage_taken = atoi(val);  // (percent)
        else if (!strcmp(key, "damage_dealt")) g_settings.damage_dealt = atoi(val);
        else if (!strcmp(key, "perfect_dodge_window")) g_settings.perfect_dodge_window = atoi(val);  // (percent)
        else if (!strcmp(key, "perfect_guard_window")) g_settings.perfect_guard_window = atoi(val);
        else if (!strcmp(key, "mirrored_world")) g_settings.mirrored_world = atoi(val) != 0;
        else if (!strcmp(key, "toggle_zl")) g_settings.toggle_zl = atoi(val) != 0;
        else if (!strcmp(key, "guard_crouch") || !strcmp(key, "guard_scope")) {
            int mode = atoi(val);
            if (mode < 0 || mode >= GUARD_ACTION_COUNT) mode = GUARD_ACTION_ON;
            if (!strcmp(key, "guard_crouch")) g_settings.guard_crouch = mode;
            else g_settings.guard_scope = mode;
        }
        else if (!strcmp(key, "toggle_zr")) g_settings.toggle_zr = atoi(val) != 0;
        else if (!strcmp(key, "toggle_sprint")) g_settings.toggle_sprint = atoi(val) != 0;
        else if (!strcmp(key, "menu_text_size")) g_settings.menu_text_size = atoi(val);
        else if (!strcmp(key, "old_ui")) g_settings.old_ui = atoi(val) != 0;
        else if (!strcmp(key, "menu_remember_pos")) g_settings.menu_remember_pos = atoi(val) != 0;
        else if (!strcmp(key, "haze")) {  // (percent; an older ini's 0-50 reads as 75: HAZE_MIN)
            int v = atoi(val);
            g_settings.haze = v < HAZE_MIN ? HAZE_MIN : v > HAZE_MAX ? HAZE_MAX : v;
        }
        else if (!strcmp(key, "haze_low")) {  // (#915: below the menu's minimum, from this file only; -1 or none: unset)
            int v = atoi(val);
            g_settings.haze_low = v >= 0 && v < HAZE_MIN ? v : -1;
        }
        else if (!strcmp(key, "volumetric_fog")) g_settings.volumetric_fog = atoi(val) != 0;
        else if (!strcmp(key, "bloom")) {
            int v = atoi(val);
            // backward compat: old files have 0/1; treat 1 as 100
            if (version < 7 && v == 1) v = 100;
            g_settings.bloom = v >= 0 && v <= 200 ? v : 100;
        }
        else if (!strcmp(key, "depth_of_field")) g_settings.depth_of_field = atoi(val) != 0;
        else if (!strcmp(key, "map_zoom_blur")) g_settings.map_zoom_blur = atoi(val) != 0;
        else if (!strcmp(key, "menu_blur")) g_settings.menu_blur = atoi(val) != 0;
        else if (!strcmp(key, "cut_grass")) g_settings.cut_grass = atoi(val) != 0;
        else if (!strcmp(key, "wind_strength")) g_settings.wind_strength = atoi(val);  // (wind.c keeps it in its range)
        else if (!strcmp(key, "ambient_occlusion")) g_settings.ambient_occlusion = atoi(val) != 0;
        else if (!strcmp(key, "finer_ao")) g_settings.finer_ao = atoi(val) < 0 || atoi(val) >= FINER_AO_COUNT ? FINER_AO_FULL : atoi(val);
        else if (!strcmp(key, "debanding")) g_settings.debanding = atoi(val) != 0;
        else if (!strcmp(key, "vignette")) g_settings.vignette = atoi(val) != 0;
        else if (!strcmp(key, "film_grain")) g_settings.film_grain = atoi(val) != 0;
        else if (!strcmp(key, "contact_shadows")) {  // (percent; the menu offers 0, 50 and 100)
            int v = atoi(val);
            g_settings.contact_shadows = v < 0 ? 0 : v > 100 ? 100 : v;
        }
        else if (!strcmp(key, "local_lights")) g_settings.local_lights = atoi(val) != 0;
        else if (!strcmp(key, "light_shafts")) g_settings.light_shafts = atoi(val) != 0;
        else if (!strcmp(key, "grass")) g_settings.grass = atoi(val) != 0;
        else if (!strcmp(key, "grass_quads")) g_settings.grass_quads = atoi(val) != 0;
        else if (!strcmp(key, "fixed_lod")) {  // (removed, #1395: the key of older files is left unread)
            if (atoi(val)) LOG("[settings] %s: fixed_lod 1 ignored: Fixed high LOD was removed\n", SETTINGS_FILE);
        }
        else if (!strcmp(key, "grass_distance")) {
            g_settings.grass_distance = GRASS_DIST_FOLLOW;
            for (int i = 0; i < GRASS_DIST_COUNT; i++)
                if (!strcmp(val, k_grass_dist[i])) g_settings.grass_distance = i;
        }
        else if (!strcmp(key, "lens_flare")) g_settings.lens_flare = atoi(val) != 0;
        else if (!strcmp(key, "tone_mapper")) g_settings.tone_mapper = atoi(val) != 0;
        // (dynamic_resolution, the game's own counters, did nothing and was saved on: not read. The frame-rate one is
        // the upscaler's Dynamic mode, upscale_quality.)
        else if (!strcmp(key, "fast_fma")) g_settings.fast_fma = atoi(val) != 0;
        else if (!strcmp(key, "colour_exposure")) g_settings.color_exposure = (int)lroundf((float)atof(val) * 10);  // (EV)
        else if (!strcmp(key, "colour_contrast")) g_settings.color_contrast = atoi(val);  // (percent)
        else if (!strcmp(key, "colour_saturation")) g_settings.color_saturation = atoi(val);
        else if (!strcmp(key, "colour_temperature")) g_settings.color_temperature = atoi(val);
        else if (!strcmp(key, "colour_tint")) g_settings.color_tint = atoi(val);
        else if (!strcmp(key, "lamp_colour")) g_settings.lamp_colour = atoi(val);
        else if (!strcmp(key, "lamp_hue")) g_settings.lamp_hue = atoi(val);
        else if (!strcmp(key, "lamp_saturation")) g_settings.lamp_saturation = atoi(val);
        else if (!strcmp(key, "lamp_strength")) g_settings.lamp_strength = atoi(val);
        else if (!strcmp(key, "fire_colour")) g_settings.fire_colour = atoi(val);
        else if (!strcmp(key, "fire_hue")) g_settings.fire_hue = atoi(val);
        else if (!strcmp(key, "fire_saturation")) g_settings.fire_saturation = atoi(val);
        else if (!strcmp(key, "fire_strength")) g_settings.fire_strength = atoi(val);
        else if (!strcmp(key, "cycle_colour")) g_settings.cycle_colour = atoi(val);
        else if (!strcmp(key, "cycle_hue")) g_settings.cycle_hue = atoi(val);
        else if (!strcmp(key, "cycle_saturation")) g_settings.cycle_saturation = atoi(val);
        else if (!strcmp(key, "cycle_strength")) g_settings.cycle_strength = atoi(val);
        else if (!strcmp(key, "colour_lut")) {  // (none: no LUT)
            snprintf(g_settings.color_lut, sizeof g_settings.color_lut, "%s", strcmp(val, "none") ? val : "");
            g_settings.color_lut_set = true;
        }
        else if (!strcmp(key, "clarity")) {
            g_settings.color_look = look_index(val);
            if (!g_settings.color_look && val[0] && strcmp(val, "off")) LOG("[settings] clarity = %s: no such look, Off\n", val);
        }
        else if (!strcmp(key, "colour_lut_strength")) g_settings.color_lut_strength = atoi(val);  // (percent)
        else if (!strcmp(key, "game_memory_mb")) g_settings.game_memory_mb = atoi(val);  // (0: the game's own)
        else if (!strcmp(key, "sharper_menus"))  // (off / 2x / 4x)
            g_settings.sharper_menus = !strcmp(val, "4x") ? 4 : !strcmp(val, "2x") ? 2 : 0;
        else if (!strcmp(key, "sharper_text"))  // (off / 2x / 4x)
            g_settings.sharper_text = !strcmp(val, "4x") ? 4 : !strcmp(val, "2x") ? 2 : 0;
        else if (!strcmp(key, "shadow_resolution"))  // (console / high / ultra / extreme)
            g_settings.shadow_res = !strcmp(val, "extreme") ? SHADOW_EXTREME : !strcmp(val, "ultra") ? SHADOW_ULTRA
                                  : !strcmp(val, "high") ? SHADOW_HIGH : !strcmp(val, "potato") ? SHADOW_POTATO
                                  : SHADOW_CONSOLE;
        else if (!strcmp(key, "text_language")) {  // (a region language: USen, EUes, ...; auto)
            g_settings.text_language = 0;
            for (int i = 1; i < g_ntext_languages; i++)
                if (!strcmp(val, language_text_key(i))) g_settings.text_language = i;
        }
        else if (!strcmp(key, "voice_language")) {  // (a Voice/ folder; text)
            g_settings.voice_language = 0;
            for (int i = 1; i < g_nvoice_languages; i++)
                if (!strcmp(val, g_voice_languages[i].folder)) g_settings.voice_language = i;
        }
        else if (!strcmp(key, "menu_tip_seen")) g_settings.menu_tip_seen = atoi(val) != 0, tip_key = true;
        else bind_settings_load(key, val);  // bind_pad_* / bind_key_*: runtime/hle/bindings.c
    }
    fclose(f);
    weather_load_forecast_options();
    if (version < 2) {
        // internal resolution: a share of the display is now the upscaler's nearest mode (75%: Ultra Quality,
        // 1 / 1.3; 50% and 25%: Performance, 1 / 2); the upscaler itself is kept (bilinear: Off)
        bool q75 = !strcmp(old_res, "75%") || !strcmp(old_res, "67%");
        bool low = q75 || !strcmp(old_res, "50%") || !strcmp(old_res, "25%");
        g_settings.upscale_quality = q75 ? UPQ_ULTRA : low ? UPQ_PERFORMANCE : UPQ_QUALITY;
        if (fabsf(g_settings.mouse_sens - 1.0f) < 0.005f) g_settings.mouse_sens = MOUSE_SENS_DEFAULT;
        LOG("[settings] %s is from an older version (resolution %s): upscaler %d, mode %d, mouse %.2f\n",
            SETTINGS_FILE, old_res[0] ? old_res : "-", g_settings.upscaler, g_settings.upscale_quality,
            g_settings.mouse_sens);
    }
#ifndef SW_METAL
    if (version < 3 && g_settings.upscaler == UPSCALE_FSR1) {
        bool lower = version < 2 && (!strcmp(old_res, "75%") || !strcmp(old_res, "67%") || !strcmp(old_res, "50%") ||
                                     !strcmp(old_res, "25%"));
        if (!lower) g_settings.upscaler = UPSCALE_OFF;
        LOG("[settings] %s: version %d upscaler fsr1 -> %s\n", SETTINGS_FILE, version, lower ? "fsr1" : "off");
    }
#endif
    if (version < 4 && !g_settings.async_shaders) {
        g_settings.async_shaders = true;
        LOG("[settings] %s: version %d async_shaders 0 -> 1 (the new default)\n", SETTINGS_FILE, version);
    }
    if (version < 8 && g_settings.sparse_heap == SPARSE_HEAP_OFF) g_settings.sparse_heap = SPARSE_HEAP_AUTO;
    if (version < 6 && g_settings.achievements) {
        g_settings.achievements = false;  // (off for everyone once: who wants them turns them on again)
        LOG("[settings] %s: version %d achievements 1 -> 0 (off by default now)\n", SETTINGS_FILE, version);
    }
    if (version < 9) settings_step_9(rt_local_key);
    if (!tip_key) g_settings.menu_tip_seen = true;  // (a settings file from before the note: not a first launch)
    if (g_settings.volume < 0) g_settings.volume = 0;
    if (g_settings.volume > 2) g_settings.volume = 2;
    if (g_settings.shrine_sensor_volume < 0) g_settings.shrine_sensor_volume = 0;
    if (g_settings.shrine_sensor_volume > 100) g_settings.shrine_sensor_volume = 100;
    if (g_settings.music_volume < 0) g_settings.music_volume = 0;
    if (g_settings.music_volume > 100) g_settings.music_volume = 100;
    if (g_settings.voice_volume < 0) g_settings.voice_volume = 0;
    if (g_settings.voice_volume > 100) g_settings.voice_volume = 100;
    if (g_settings.sfx_volume < 0) g_settings.sfx_volume = 0;
    if (g_settings.sfx_volume > 100) g_settings.sfx_volume = 100;
    g_settings.tilinkbeats_volume = g_settings.tilinkbeats_volume < 0 ? 0 : g_settings.tilinkbeats_volume > 100 ? 100 : g_settings.tilinkbeats_volume;
    if (g_settings.antialias != AA_OFF) g_settings.game_fxaa = false;  // (one anti-aliasing at a time: settings_aa_row)
    handheld_first_setup();
    if (settings_handheld()) {  // (neither is offered on one)
        g_settings.fps_display = false;
        if (g_settings.fps_limit <= 0) g_settings.fps_limit = FPS_DEFAULT;
    }
    if (g_settings.fps_limit < 0) g_settings.fps_limit = 0;
    if (g_settings.fps_limit > 0) {  // (a frame rate not offered: the nearest one that is)
        const int *fps;
        int nfps = fps_choices(&fps), best = FPS_DEFAULT;
        for (int i = 0; i < nfps; i++)
            if (fps[i] && abs(fps[i] - g_settings.fps_limit) < abs(best - g_settings.fps_limit)) best = fps[i];
        g_settings.fps_limit = best;
    }
    { extern float winsize_refresh_rate(void); settings_fps_for_display(winsize_refresh_rate()); }  // (a reboot: known)
    if (!(g_settings.mouse_sens >= 0.1f && g_settings.mouse_sens <= 10.0f)) g_settings.mouse_sens = MOUSE_SENS_DEFAULT;
    if (!(g_settings.mouse_sens_y >= 0.5f && g_settings.mouse_sens_y <= 2.0f)) g_settings.mouse_sens_y = 1.0f;
    if (!(g_settings.motion_sens >= 0.1f && g_settings.motion_sens <= 10.0f)) g_settings.motion_sens = 1.0f;
    if (!(g_settings.motion_sens_y >= 0.5f && g_settings.motion_sens_y <= 2.0f)) g_settings.motion_sens_y = 1.0f;
    if (!(g_settings.shrine_stick_sens >= 0.1f && g_settings.shrine_stick_sens <= 10.0f)) g_settings.shrine_stick_sens = 1.0f;
    if (g_settings.motion_source < 0 || g_settings.motion_source >= MOTION_SOURCE_COUNT) g_settings.motion_source = MOTION_SOURCE_AUTO;
    if (g_settings.input_source < 0 || g_settings.input_source >= INPUT_SOURCE_COUNT) g_settings.input_source = INPUT_SOURCE_AUTO;
    if (g_settings.fov < 50 || g_settings.fov > 200) g_settings.fov = 100;
    if (g_settings.hud_size != 0 && (g_settings.hud_size < 50 || g_settings.hud_size > 150)) g_settings.hud_size = 100;
    if (g_settings.text_size < 85 || g_settings.text_size > 150) g_settings.text_size = 100;
    if (g_settings.menu_speed < 70 || g_settings.menu_speed > 300) g_settings.menu_speed = 100;
#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))
    g_settings.color_exposure = CLAMP(g_settings.color_exposure, -20, 20);
    g_settings.color_contrast = CLAMP(g_settings.color_contrast, -50, 50);
    g_settings.color_saturation = CLAMP(g_settings.color_saturation, -100, 100);
    g_settings.color_temperature = CLAMP(g_settings.color_temperature, -100, 100);
    g_settings.color_tint = CLAMP(g_settings.color_tint, -100, 100);
    g_settings.color_lut_strength = CLAMP(g_settings.color_lut_strength, 0, 100);
    for (int k = 0; k < LIGHT_KIND_COUNT; k++) {
        int *lc = light_colour_fields(k);
        lc[0] = CLAMP(lc[0], 0, g_light_colour_count - 1), lc[1] = CLAMP(lc[1], 0, 355);
        lc[2] = CLAMP(lc[2], 0, 200), lc[3] = CLAMP(lc[3], 25, 300);
    }
    g_settings.colour_vision_strength = CLAMP(g_settings.colour_vision_strength, 10, 100);
    g_settings.stick_cam_x = CLAMP(g_settings.stick_cam_x, STICK_CAM_MIN, STICK_CAM_MAX);
    g_settings.screen_filter_strength = CLAMP(g_settings.screen_filter_strength, 0, 100);
    g_settings.screen_filter_size = CLAMP(g_settings.screen_filter_size, 2, 24);
    g_settings.screen_filter_curve = CLAMP(g_settings.screen_filter_curve, 0, 100);
    g_settings.stick_cam_y = CLAMP(g_settings.stick_cam_y, STICK_CAM_MIN, STICK_CAM_MAX);
    g_settings.menu_text_size = CLAMP(g_settings.menu_text_size, 80, 150);
    g_settings.rumble_strength = CLAMP(g_settings.rumble_strength, RUMBLE_STRENGTH_MIN, RUMBLE_STRENGTH_MAX);
    if (g_settings.dualsense_speaker_mode < DS_SPEAKER_OFF || g_settings.dualsense_speaker_mode >= DS_SPEAKER_COUNT)
        g_settings.dualsense_speaker_mode = DS_SPEAKER_OFF;
    g_settings.dualsense_speaker_volume = CLAMP(g_settings.dualsense_speaker_volume, DS_SPEAKER_VOL_MIN, DS_SPEAKER_VOL_MAX);
    g_settings.dualsense_speaker_main = CLAMP(g_settings.dualsense_speaker_main, DS_SPEAKER_MAIN_MODE, 100);
    g_settings.weapon_wear = CLAMP(g_settings.weapon_wear, WEAPON_WEAR_MIN, WEAPON_WEAR_MAX);
    if (g_settings.no_weapon_wear) g_settings.weapon_wear = 0;  // (Unbreakable weapons is Weapon wear's Fairy, 0x)
    g_settings.cryonis_blocks = CLAMP(g_settings.cryonis_blocks, 3, CRYONIS_MAX);
    g_settings.climb_speed = CLAMP(g_settings.climb_speed, 50, 300);
    g_settings.swim_speed = CLAMP(g_settings.swim_speed, 50, 300);
    g_settings.run_speed = CLAMP(g_settings.run_speed, 50, 300);
    g_settings.sprint_speed = CLAMP(g_settings.sprint_speed, 50, 300);
    if ((g_settings.perfect_dodge_window < 100 && g_settings.perfect_dodge_window != 0) ||  // (0: off)
        g_settings.perfect_dodge_window > PERFECT_DODGE_WINDOW_MAX)
        g_settings.perfect_dodge_window = 100;
    if (g_settings.perfect_guard_window < 100 || g_settings.perfect_guard_window > PERFECT_GUARD_WINDOW_MAX)
        g_settings.perfect_guard_window = 100;
    if (g_settings.item_multiplier != 2 && g_settings.item_multiplier != 4 && g_settings.item_multiplier != 8)
        g_settings.item_multiplier = 1;
#undef CLAMP
    for (int i = 0; i < 2; i++)
        if (!(g_settings.stick_deadzone[i] >= 0 && g_settings.stick_deadzone[i] <= 0.5f))
            g_settings.stick_deadzone[i] = STICK_DEADZONE_DEFAULT;
    pc_controls_env();
    gyro_startup_overrides();
    hdr_look_init_peak();
    aq_seen = aq_read();
    LOG("[settings] loaded %s\n", SETTINGS_FILE);
}

static atomic_bool save_held, save_wanted;

// The DLSS model (dlss_preset) and the room for armor (more_armor) are only changed with the game closed. While it runs,
// every save keeps what the file has: one put there meanwhile is for the next start, and isn't lost.
static atomic_bool game_on;
typedef struct { int dlss_preset; bool more_armor; } ClosedOnly;
static ClosedOnly closed_only_in_file(void) {
    ClosedOnly v = {g_settings.dlss_preset, g_settings.more_armor};
    FILE *f = fopen(SETTINGS_FILE, "r");
    char line[256], val[16];
    int on;
    while (f && fgets(line, sizeof line, f)) {
        val[0] = 0;
        if (sscanf(line, " dlss_preset = %15s", val) == 1) v.dlss_preset = dlss_preset_of(val);
        else if (sscanf(line, " more_armor = %d", &on) == 1) v.more_armor = on != 0;
    }
    if (f) fclose(f);
    return v;
}
void settings_game(bool on) {
    if (!on) {  // (back on the start screen: what the next start will use)
        ClosedOnly v = closed_only_in_file();
        g_settings.dlss_preset = v.dlss_preset, g_settings.more_armor = v.more_armor;
    }
    atomic_store(&game_on, on);
}

void settings_save(void) {
    if (atomic_load(&save_held)) { atomic_store(&save_wanted, true); return; }
    settings_save_to(SETTINGS_FILE);
}

void settings_save_hold(bool on) {
    atomic_store(&save_held, on);
    if (!on && atomic_exchange(&save_wanted, false)) settings_save();
}

bool settings_save_to(const char *path) {
    aq_note_by_hand();
    ClosedOnly closed = {g_settings.dlss_preset, g_settings.more_armor};
    if (atomic_load(&game_on)) closed = closed_only_in_file();  // (before the file is emptied)
    int dp = closed.dlss_preset;
    FILE *f = fopen(path, "w");
    if (!f) { LOG("[settings] cannot write %s\n", path); return false; }
    fprintf(f, "# Savage Wind settings (edited from the in-game menu: F1, Esc, or Minus+Plus on a controller)\n");
    fprintf(f, "settings_version = %d\n", SETTINGS_VERSION);
    fprintf(f, "fullscreen = %d\n", g_settings.fullscreen);
    int fm = g_settings.fullscreen_mode;
    fprintf(f, "fullscreen_mode = %s\n", k_fsmode[fm >= 0 && fm < FSMODE_COUNT ? fm : FSMODE_AUTO]);
    if (g_settings.display > 0) fprintf(f, "display = %d %s\n", g_settings.display, g_settings.display_name);
    else fprintf(f, "display = auto\n");
    fprintf(f, "# Vulkan GPU index from the startup log, or auto; restart after changing\n");
    if (g_settings.gpu >= 0) fprintf(f, "gpu = %d\n", g_settings.gpu);
    else fprintf(f, "gpu = auto\n");
    if (g_settings.config_w > 0 || g_settings.config_max) {  // (Savage Wind Configuration's window, not the game's)
        char size[32] = "default";
        if (g_settings.config_w > 0) snprintf(size, sizeof size, "%dx%d", g_settings.config_w, g_settings.config_h);
        fprintf(f, "config_window = %s%s\n", size, g_settings.config_max ? " maximized" : "");
    }
    if (g_settings.window_w > 0 && g_settings.window_h > 0)
        fprintf(f, "window_size = %dx%d\n", g_settings.window_w, g_settings.window_h);
    else
        fprintf(f, "window_size = default\n");
    if (g_settings.fps_display)
        fprintf(f, "frame_rate = display\n");
    else if (g_settings.fps_limit > 0)
        fprintf(f, "frame_rate = %d\n", g_settings.fps_limit);
    else
        fprintf(f, "frame_rate = off\n");
    int vs = g_settings.vsync >= 0 && g_settings.vsync < VSYNC_COUNT ? g_settings.vsync : VSYNC_DEFAULT;
    fprintf(f, "vsync = %s\n", k_vsync[vs]);
    fprintf(f, "volume = %.2f\n", g_settings.volume);
    int ao = g_settings.audio_output >= 0 && g_settings.audio_output < AUDIO_OUT_COUNT ? g_settings.audio_output : AUDIO_OUT_STEREO;
    fprintf(f, "audio_output = %s\n", k_audio_out[ao]);
    fprintf(f, "reverb = %d\n", g_settings.reverb);
    fprintf(f, "movie_audio = %d\n", g_settings.movie_audio);
    fprintf(f, "mute_unfocused = %d\n", g_settings.mute_unfocused);
    fprintf(f, "shrine_sensor_volume = %d\n", g_settings.shrine_sensor_volume);
    fprintf(f, "music_volume = %d\n", g_settings.music_volume);
    fprintf(f, "voice_volume = %d\n", g_settings.voice_volume);
    fprintf(f, "sfx_volume = %d\n", g_settings.sfx_volume);
    fprintf(f, "amiibo_reader = %s\n", g_settings.amiibo_reader[0] ? g_settings.amiibo_reader : "none");
    fprintf(f, "unlimited_amiibo = %d\n", g_settings.unlimited_amiibo);
    fprintf(f, "perf_overlay = %s\n", g_settings.perf_overlay == PERF_FULL ? "full" : g_settings.perf_overlay == PERF_FPS ? "fps" : "off");
    static const char *const ups[UPSCALE_COUNT] = {"off", "metalfx", "fsr1", "fsr3", "dlss", "fsr4", "xess"};
    int u = g_settings.upscaler, uq = g_settings.upscale_quality;
    fprintf(f, "upscaler = %s\n", u >= 0 && u < UPSCALE_COUNT ? ups[u] : "off");
    fprintf(f, "upscaler_quality = %s\n", k_quality[uq >= 0 && uq < UPQ_COUNT ? uq : UPQ_QUALITY]);
    fprintf(f, "dlss_preset = %s\n", k_dlss_preset[dp >= 0 && dp < DLSS_PRESET_OPT_COUNT ? dp : DLSS_PRESET_OPT_AUTO]);
    {
        static const int rs[RSCALE_COUNT] = {50, 75, 100, 125, 150, 200};
        int r = g_settings.render_scale;
        fprintf(f, "render_scale = %d\n", rs[r >= 0 && r < RSCALE_COUNT ? r : RSCALE_100]);
    }
    fprintf(f, "antialias = %s\n", g_settings.antialias == AA_TAA ? "taa" : g_settings.antialias == AA_SMAA ? "smaa" : "off");
    fprintf(f, "game_fxaa = %d\n", g_settings.game_fxaa ? 1 : 0);
    fprintf(f, "wet_fix = %d\n", g_settings.wet_fix ? 1 : 0);
    fprintf(f, "rt = %d\nrt_shadows = %d\nrt_reflections = %d\nrt_offscreen = %d\nrt_samples = %d\nrt_distance = %d\n", g_settings.rt ? 1 : 0,
            g_settings.rt_shadows ? 1 : 0, g_settings.rt_reflections ? 1 : 0, g_settings.rt_offscreen ? 1 : 0, g_settings.rt_samples,
            g_settings.rt_distance);
    fprintf(f, "rt_opaque = %d\nrt_resolution = %d\nrt_indirect = %d\nrt_local = %d\nrt_ao = %d\n", g_settings.rt_opaque ? 1 : 0, g_settings.rt_resolution == 1 ? 1 : 0,
            g_settings.rt_indirect ? 1 : 0, g_settings.rt_local ? 1 : 0, g_settings.rt_ao ? 1 : 0);
    {
        static const char *const names[STARS_COUNT] = {"original", "bright", "brighter", "brightest"};
        fprintf(f, "stars = %s\n", names[g_settings.stars >= 0 && g_settings.stars < STARS_COUNT ? g_settings.stars : 0]);
    }
    int an = g_settings.anisotropy;
    if (an >= 1 && an <= 4) fprintf(f, "anisotropy = %dx\n", 1 << an);
    else fprintf(f, "anisotropy = game\n");
    int lb = g_settings.tex_lod_bias;
    fprintf(f, "texture_lod_bias = %s\n", k_tex_lod_bias[lb >= 0 && lb < TEX_LOD_COUNT ? lb : TEX_LOD_DEFAULT]);
    fprintf(f, "sharpening = %d\n", g_settings.sharpening * 10);
    // (a number: builds that knew only FSR 3 read any non-zero value as it)
    fprintf(f, "frame_generation = %d\n", g_settings.frame_gen >= 0 && g_settings.frame_gen < FG_COUNT ? g_settings.frame_gen : FG_OFF);
    fprintf(f, "frame_generation_multiplier = %d\n", g_settings.frame_gen_mult >= FG_MULT_MIN ? g_settings.frame_gen_mult : FG_MULT_MIN);
    fprintf(f, "frame_generation_base_fps = %d\n", g_settings.fg_base_fps > 0 ? g_settings.fg_base_fps : 0);
    fprintf(f, "reflex = %d\n", g_settings.reflex > REFLEX_OFF && g_settings.reflex < REFLEX_COUNT ? g_settings.reflex : REFLEX_OFF);
    fprintf(f, "rumble = %d\n", g_settings.rumble);
    fprintf(f, "rumble_strength = %d\n", g_settings.rumble_strength);
    fprintf(f, "dualsense_haptics = %d\n", g_settings.dualsense_haptics);
    {
        int sm = g_settings.dualsense_speaker_mode;
        fprintf(f, "dualsense_speaker_mode = %s\n", k_ds_speaker[sm >= 0 && sm < DS_SPEAKER_COUNT ? sm : DS_SPEAKER_OFF]);
    }
    fprintf(f, "dualsense_speaker_volume = %d\n", g_settings.dualsense_speaker_volume);
    fprintf(f, "dualsense_speaker_main = %d\n", g_settings.dualsense_speaker_main);
    fprintf(f, "adaptive_triggers = %d\n", g_settings.adaptive_triggers);
    fprintf(f, "dualsense_lightbar = %d\n", g_settings.dualsense_lightbar);
    fprintf(f, "freecam_sticks = %d\n", g_settings.freecam_sticks);
    fprintf(f, "guide_menu_button = %d\n", g_settings.guide_menu_button);
    fprintf(f, "controller_unfocused = %d\n", g_settings.controller_unfocused);
    fprintf(f, "pause_on_pad_loss = %d\n", g_settings.pause_on_pad_loss ? 1 : 0);
    fprintf(f, "input_source = %s\n", g_input_source_keys[g_settings.input_source]);
    fprintf(f, "quick_replace_chests = %d\n", g_settings.quick_replace_chests);
    fprintf(f, "quick_replace_ground = %d\n", g_settings.quick_replace_ground);
    fprintf(f, "equip_armor_sets = %d\n", g_settings.equip_armor_sets);
    fprintf(f, "day_cycle_length = %d\n", g_settings.day_cycle_length);
    fprintf(f, "rain_frequency = %s\n", k_forecast_frequency[g_settings.rain_frequency]);
    fprintf(f, "storm_frequency = %s\n", k_forecast_frequency[g_settings.storm_frequency]);
    fprintf(f, "rain_intensity = %s\n", k_rain_intensity[g_settings.rain_intensity]);
    fprintf(f, "show_durability = %d\n", g_settings.show_durability);
    fprintf(f, "quick_drop = %d\n", g_settings.quick_drop);
    fprintf(f, "tilinkbeats_fm = %d\n", g_settings.tilinkbeats_fm);
    fprintf(f, "tilinkbeats_files = %d\n", g_settings.tilinkbeats_files);
    fprintf(f, "tilinkbeats_ytm = %d\n", g_settings.tilinkbeats_ytm);
    fprintf(f, "tilinkbeats_list = %d\n", g_settings.tilinkbeats_list);
    fprintf(f, "tilinkbeats_playlist = %s\n", g_settings.tilinkbeats_playlist[0] ? g_settings.tilinkbeats_playlist : "none");
    fprintf(f, "tilinkbeats_on_foot = %d\n", g_settings.tilinkbeats_on_foot);
    fprintf(f, "tilinkbeats_volume = %d\n", g_settings.tilinkbeats_volume);
    fprintf(f, "champion_staged_recharge = %d\n", g_settings.champion_staged_recharge);
    fprintf(f, "quick_sort = %d\n", g_settings.quick_sort);
    fprintf(f, "discord_rpc = %d\n", g_settings.discord_rpc);
    if (g_settings.discord_app_id[0]) fprintf(f, "discord_app_id = %s\n", g_settings.discord_app_id);
    fprintf(f, "compendium_default_pictures = %d\n", g_settings.compendium_default_pictures);
    fprintf(f, "album_hq_export = %d\n", g_settings.album_hq_export ? 1 : 0);
    fprintf(f, "achievements = %d\n", g_settings.achievements ? 1 : 0);
    int ap = g_settings.ach_popup_style;
    fprintf(f, "ach_popup_style = %s\n", g_ach_popup_keys[ap >= 0 && ap < ACH_POPUP_COUNT ? ap : ACH_POPUP_CLASSIC]);
    fprintf(f, "ach_progress_popups = %d\n", g_settings.ach_progress_popups ? 1 : 0);
    fprintf(f, "manual_reward_claim = %d\n", g_settings.manual_reward_claim ? 1 : 0);
    fprintf(f, "achievement_rewards = %d\n", g_settings.achievement_rewards ? 1 : 0);
    fprintf(f, "autosave_achievements = %d\n", g_settings.autosave_achievements ? 1 : 0);
    fprintf(f, "ach_report = %d\n", g_settings.ach_report ? 1 : 0);
    fprintf(f, "ach_pause_on_cheats = %d\n", g_settings.ach_pause_on_cheats ? 1 : 0);
    fprintf(f, "dpad_move = %d\n", g_settings.dpad_move);
    fprintf(f, "menu_wrap = %d\n", g_settings.menu_wrap);
    fprintf(f, "menu_xbox_ab = %d\n", g_settings.menu_xbox_ab ? 1 : 0);
    fprintf(f, "game_menu_swap_ab = %d\n", g_settings.game_menu_swap_ab ? 1 : 0);
    fprintf(f, "prompts_follow = %d\n", g_settings.prompts_follow);
    fprintf(f, "left_stick_deadzone = %.0f\n", g_settings.stick_deadzone[0] * 100);
    fprintf(f, "right_stick_deadzone = %.0f\n", g_settings.stick_deadzone[1] * 100);
    fprintf(f, "rstick_rotation = %s\n",
            k_rstick_rot[g_settings.rstick_rotation >= 0 && g_settings.rstick_rotation < RSTICK_ROT_COUNT
                             ? g_settings.rstick_rotation : RSTICK_ROT_0]);
    fprintf(f, "menu_stick_debounce = %d\n", g_settings.menu_stick_debounce ? 1 : 0);
    fprintf(f, "mouse_camera = %d\n", g_settings.mouse_camera);
    fprintf(f, "mouse_bow = %d\n", g_settings.pc_bow);
    fprintf(f, "pc_cursor = %d\n", g_settings.pc_cursor);
    fprintf(f, "custom_cursor = %d\n", g_settings.custom_cursor ? 1 : 0);
    fprintf(f, "mouse_sensitivity = %.2f\n", g_settings.mouse_sens);
    fprintf(f, "mouse_vertical_sensitivity = %.2f\n", g_settings.mouse_sens_y);
    fprintf(f, "mouse_invert_y = %d\n", g_settings.mouse_invert_y);
    fprintf(f, "pc_gyro = %d\n", g_settings.pc_gyro);
    fprintf(f, "gyro_scene = %d\n", g_settings.gyro_scene);
    int ms = g_settings.motion_source;
    fprintf(f, "motion_source = %s\n", g_motion_source_keys[ms >= 0 && ms < MOTION_SOURCE_COUNT ? ms : MOTION_SOURCE_AUTO]);
    fprintf(f, "motion_sensitivity = %.2f\n", g_settings.motion_sens);
    fprintf(f, "motion_vertical_sensitivity = %.2f\n", g_settings.motion_sens_y);
    fprintf(f, "motion_lean = %d\n", g_settings.motion_lean ? 1 : 0);
    if (g_settings.motion_dsu_axes[0]) fprintf(f, "motion_dsu_axes = %s\n", g_settings.motion_dsu_axes);
    static const char *const inv[4] = {"off", "up_down", "left_right", "both"};
    fprintf(f, "motion_invert = %s\n", inv[g_settings.motion_invert & 3]);
    fprintf(f, "shrine_stick_sensitivity = %.2f\n", g_settings.shrine_stick_sens);
    fprintf(f, "shrine_stick_invert = %s\n", inv[g_settings.shrine_stick_invert & 3]);
    fprintf(f, "button_icons = %s\n", k_icons[g_settings.button_icons >= 0 && g_settings.button_icons < ICONS_COUNT ?
                                                g_settings.button_icons : ICONS_AUTO]);
    fprintf(f, "button_layout = %s\n",
            k_button_layout[g_settings.button_layout >= 0 && g_settings.button_layout < BUTTON_LAYOUT_COUNT ?
                                g_settings.button_layout : BUTTON_LAYOUT_AUTO]);
    fprintf(f, "async_shaders = %d\n", g_settings.async_shaders);
    fprintf(f, "dlss_download = %d\n", g_settings.dlss_download);
    fprintf(f, "xess_download = %d\n", g_settings.xess_download);
    fprintf(f, "precompile_shaders = %d\n", g_settings.precompile_shaders);
    fprintf(f, "start_in_config = %d\n", g_settings.start_in_config);
    fprintf(f, "start_picture = %d\n", g_settings.start_picture);
    fprintf(f, "boot_picture = %d\n", g_settings.boot_picture);
    fprintf(f, "check_updates = %d\n", g_settings.check_updates);
    fprintf(f, "update_channel = %s\n", g_settings.update_channel == 1 ? "stable" : g_settings.update_channel == 2 ? "nightly" : "auto");
    fprintf(f, "companion_apps = %d\n", g_settings.companion_apps);
    fprintf(f, "swmm_mods = %d\n", g_settings.swmm_mods);
    static const char *const shadow[SHADOW_COUNT] = {"console", "high", "ultra", "extreme", "potato"};
    int sr = g_settings.shadow_res;
    fprintf(f, "shadow_resolution = %s\n", shadow[sr >= 0 && sr < SHADOW_COUNT ? sr : SHADOW_CONSOLE]);
    fprintf(f, "sharper_menus = %s\n", g_settings.sharper_menus == 4 ? "4x" : g_settings.sharper_menus == 2 ? "2x" : "off");
    fprintf(f, "sharper_text = %s\n", g_settings.sharper_text == 4 ? "4x" : g_settings.sharper_text == 2 ? "2x" : "off");
    fprintf(f, "wide_view = %d\n", g_settings.wide_view);
    fprintf(f, "hud_edges = %d\n", g_settings.hud_edges);
    fprintf(f, "cutscenes_16_9 = %d\n", g_settings.cutscenes_16_9);
    fprintf(f, "hdr = %s\n", k_hdr[g_settings.hdr >= 0 && g_settings.hdr < HDR_COUNT ? g_settings.hdr : HDR_AUTO]);
    fprintf(f, "sparse_heap = %s\n", k_sparse_heap[g_settings.sparse_heap >= 0 && g_settings.sparse_heap < SPARSE_HEAP_COUNT ?
                                                       g_settings.sparse_heap : SPARSE_HEAP_AUTO]);
    fprintf(f, "scene_copies = %s\n", k_scene_copies[g_settings.scene_copies >= 0 && g_settings.scene_copies < SCENE_COPIES_COUNT ?
                                                         g_settings.scene_copies : SCENE_COPIES_AUTO]);
    if (g_settings.hdr_white) fprintf(f, "hdr_paper_white = %d\n", g_settings.hdr_white);
    if (g_settings.game_memory_mb) fprintf(f, "game_memory_mb = %d\n", g_settings.game_memory_mb);
    if (g_settings.hdr_peak_nits) fprintf(f, "hdr_peak_nits = %d\n", g_settings.hdr_peak_nits);
    if (g_settings.hdr_game_nits) fprintf(f, "hdr_game_nits = %d\n", g_settings.hdr_game_nits);
    fprintf(f, "hdr_ui_nits = %d\n", g_settings.hdr_ui_nits);  // (0: the scene's white, a state worth keeping)
    fprintf(f, "hdr_hue = %d\n", g_settings.hdr_hue);
    fprintf(f, "hdr_blowout = %d\n", g_settings.hdr_blowout);
    fprintf(f, "hdr_sdr_blend = %d\n", g_settings.hdr_sdr_blend);
    fprintf(f, "hdr_vanilla_saturation = %d\n", g_settings.hdr_vanilla_saturation);
    fprintf(f, "hdr_bloom = %d\n", g_settings.hdr_bloom);
    fprintf(f, "hdr_clamp = %d\n", g_settings.hdr_clamp);
    fprintf(f, "hdr_tonemapper = %d\n", g_settings.hdr_tonemapper);
    fprintf(f, "hdr_exposure = %d\n", g_settings.hdr_exposure);
    fprintf(f, "hdr_highlights = %d\n", g_settings.hdr_highlights);
    fprintf(f, "hdr_shadows = %d\n", g_settings.hdr_shadows);
    fprintf(f, "hdr_contrast = %d\n", g_settings.hdr_contrast);
    fprintf(f, "hdr_saturation = %d\n", g_settings.hdr_saturation);
    fprintf(f, "hdr_highlight_saturation = %d\n", g_settings.hdr_highlight_saturation);
    fprintf(f, "hdr_flare = %d\n", g_settings.hdr_flare);
    fprintf(f, "hdr_gamma = %d\n", g_settings.hdr_gamma);
    fprintf(f, "hdr_preset = %d\n", g_settings.hdr_preset);
    for (int i = 0; i < 3; i++) {
        const int *v = g_settings.hdr_look[i];
        fprintf(f, "hdr_look%d = %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n", i + 1,
                v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13],
                v[14], v[15], v[16], v[17]);
    }
    fprintf(f, "field_of_view = %d\n", g_settings.fov);
    fprintf(f, "hud_size = %d\n", g_settings.hud_size);
    fprintf(f, "text_size = %d\n", g_settings.text_size);
    fprintf(f, "dynamic_hud = %d\n", g_settings.dynamic_hud ? 1 : 0);
    fprintf(f, "hud_hide_hearts = %d\n", g_settings.hud_hide_hearts ? 1 : 0);
    fprintf(f, "hud_hide_stamina = %d\n", g_settings.hud_hide_stamina ? 1 : 0);
    fprintf(f, "hud_hide_abilities = %d\n", g_settings.hud_hide_abilities ? 1 : 0);
    fprintf(f, "hud_hide_minimap = %d\n", g_settings.hud_hide_minimap ? 1 : 0);
    fprintf(f, "hud_hide_sensors = %d\n", g_settings.hud_hide_sensors ? 1 : 0);
    fprintf(f, "hud_hide_enemy_bars = %d\n", g_settings.hud_hide_enemy_bars ? 1 : 0);
    fprintf(f, "hud_hide_awareness = %d\n", g_settings.hud_hide_awareness ? 1 : 0);
    fprintf(f, "enemy_hp_numbers = %d\n", g_settings.enemy_hp_numbers ? 1 : 0);
    fprintf(f, "hud_hide_prompts = %d\n", g_settings.hud_hide_prompts ? 1 : 0);
    fprintf(f, "hud_hide_master_mode = %d\n", g_settings.hud_hide_master_mode ? 1 : 0);
    fprintf(f, "transparent_gfx_menu = %d\n", g_settings.transparent_gfx_menu ? 1 : 0);
    fprintf(f, "menu_speed = %d\n", g_settings.menu_speed);
    if (g_settings.handheld_setup) fprintf(f, "handheld_setup = 1\n");
    int dd = g_settings.draw_distance;
    fprintf(f, "draw_distance = %s\n", k_drawdist[dd >= 0 && dd < DRAWDIST_COUNT ? dd : DRAWDIST_ORIGINAL]);
    fprintf(f, "no_weapon_wear = %d\n", g_settings.no_weapon_wear);
    fprintf(f, "weapon_wear = %d\n", g_settings.weapon_wear);
    fprintf(f, "infinite_arrows = %d\n", g_settings.infinite_arrows);
    fprintf(f, "infinite_stamina = %d\n", g_settings.infinite_stamina);
    fprintf(f, "stamina_drain = %d\n", g_settings.stamina_drain);
    fprintf(f, "infinite_rupees = %d\n", g_settings.infinite_rupees);
    fprintf(f, "item_multiplier = %d\n", g_settings.item_multiplier);
    fprintf(f, "free_sprint = %d\n", g_settings.free_sprint);
    fprintf(f, "map_atlas = %d\n", g_settings.map_atlas);
    fprintf(f, "map_atlas_all = %d\n", g_settings.map_atlas_all);
    fprintf(f, "map_atlas_off = %u\n", g_settings.map_atlas_off);
    fprintf(f, "map_atlas_left = %d\n", g_settings.map_atlas_left);
    fprintf(f, "map_pins = %d\n", g_settings.map_pins);
    fprintf(f, "more_stamps = %d\n", g_settings.more_stamps);
    fprintf(f, "show_all_places = %d\n", g_settings.show_all_places);
    fprintf(f, "map_clear_rate = %d\n", g_settings.map_clear_rate);
    fprintf(f, "skip_travel_anim = %d\n", g_settings.skip_travel_anim);
    fprintf(f, "no_enemy_regen = %d\n", g_settings.no_enemy_regen);
    fprintf(f, "cook_great_success = %d\n", g_settings.cook_great_success);
    fprintf(f, "improved_horse = %d\n", g_settings.improved_horse);
    fprintf(f, "cycle_on_water = %d\n", g_settings.cycle_on_water);
    fprintf(f, "collectibles_map_koroks = %d\n", g_settings.collectibles_map_koroks);
    fprintf(f, "collectibles_map_shrines = %d\n", g_settings.collectibles_map_shrines);
    fprintf(f, "collectibles_map_bosses = %d\n", g_settings.collectibles_map_bosses);
    fprintf(f, "collectibles_map_chests = %d\n", g_settings.collectibles_map_chests);
    int wx = g_settings.weather;
    fprintf(f, "weather = %s\n", g_weather_keys[wx >= 0 && wx < WEATHER_COUNT ? wx : 0]);
    int cv = g_settings.colour_vision;
    fprintf(f, "colour_vision = %s\n", g_colour_vision_keys[cv >= 0 && cv < COLOUR_VISION_COUNT ? cv : 0]);
    fprintf(f, "colour_vision_strength = %d\n", g_settings.colour_vision_strength);
    if (g_settings.different_files) fprintf(f, "different_files = %u\n", g_settings.different_files);
    if (g_settings.game_options_first) fprintf(f, "game_options_first = %u\n", g_settings.game_options_first);
    fprintf(f, "look_head = %s\n", g_settings.look_head[0] ? g_settings.look_head : "worn");
    fprintf(f, "look_upper = %s\n", g_settings.look_upper[0] ? g_settings.look_upper : "worn");
    fprintf(f, "look_lower = %s\n", g_settings.look_lower[0] ? g_settings.look_lower : "worn");
    int sf = g_settings.screen_filter;
    fprintf(f, "screen_filter = %s\n", g_filter_keys[sf >= 0 && sf < FILTER_COUNT ? sf : 0]);
    fprintf(f, "screen_filter_strength = %d\n", g_settings.screen_filter_strength);
    fprintf(f, "outline_enemies = %d\noutline_items = %d\noutline_width = %d\n", g_settings.outline_enemies,
            g_settings.outline_items, g_settings.outline_width);
    fprintf(f, "screen_filter_size = %d\n", g_settings.screen_filter_size);
    fprintf(f, "screen_filter_curve = %d\n", g_settings.screen_filter_curve);
    fprintf(f, "screen_filter_hud = %s\n", g_settings.screen_filter_hud == 1 ? "on" : g_settings.screen_filter_hud == 2 ? "off" : "auto");
    fprintf(f, "god_mode = %d\n", g_settings.god_mode);
    fprintf(f, "health_regen = %d\n", g_settings.health_regen);
    fprintf(f, "show_health = %d\n", g_settings.show_health);
    fprintf(f, "sensor_plus_early = %d\n", g_settings.sensor_plus_early);
    fprintf(f, "sensor_shrines_too = %d\n", g_settings.sensor_shrines_too);
    fprintf(f, "korok_sensor = %d\n", g_settings.korok_sensor);
    fprintf(f, "no_fall_damage = %d\n", g_settings.no_fall_damage);
    fprintf(f, "game_speed = %d\n", g_settings.game_speed ? g_settings.game_speed : 100);
    fprintf(f, "one_hit_kill = %d\n", g_settings.one_hit_kill);
    fprintf(f, "silent_link = %d\n", g_settings.silent_link);
    fprintf(f, "hero_soul_wind = %d\n", g_settings.hero_soul_wind);
    fprintf(f, "hero_soul_electric = %d\n", g_settings.hero_soul_electric);
    fprintf(f, "hero_soul_fire = %d\n", g_settings.hero_soul_fire);
    fprintf(f, "hero_soul_water = %d\n", g_settings.hero_soul_water);
    fprintf(f, "rune_no_cd = %d\n", g_settings.rune_no_cd);
    fprintf(f, "blss = %d\n", g_settings.blss);
    fprintf(f, "champion_no_cd = %d\n", g_settings.champion_no_cd);
    fprintf(f, "no_bullet_time = %d\n", g_settings.no_bullet_time);
    fprintf(f, "skip_cutscenes = %d\n", g_settings.skip_cutscenes);
    fprintf(f, "no_rain_slip = %d\n", g_settings.no_rain_slip);
    fprintf(f, "enemies_chase_far = %d\n", g_settings.enemies_chase_far);
    fprintf(f, "horse_call_anywhere = %d\n", g_settings.horse_call_anywhere);
    fprintf(f, "cryonis_blocks = %d\n", g_settings.cryonis_blocks);
    fprintf(f, "climb_speed = %d\n", g_settings.climb_speed);
    fprintf(f, "swim_speed = %d\n", g_settings.swim_speed);
    fprintf(f, "run_speed = %d\n", g_settings.run_speed);
    fprintf(f, "sprint_speed = %d\n", g_settings.sprint_speed);
    fprintf(f, "resist_heat = %d\n", g_settings.resist_heat);
    fprintf(f, "resist_cold = %d\n", g_settings.resist_cold);
    fprintf(f, "resist_fire = %d\n", g_settings.resist_fire);
    fprintf(f, "resist_ice = %d\n", g_settings.resist_ice);
    fprintf(f, "resist_shock = %d\n", g_settings.resist_shock);
    fprintf(f, "damage_taken = %d\n", g_settings.damage_taken);
    fprintf(f, "damage_dealt = %d\n", g_settings.damage_dealt);
    fprintf(f, "perfect_dodge_window = %d\n", g_settings.perfect_dodge_window);
    fprintf(f, "perfect_guard_window = %d\n", g_settings.perfect_guard_window);
    fprintf(f, "mirrored_world = %d\n", g_settings.mirrored_world ? 1 : 0);
    fprintf(f, "toggle_zl = %d\n", g_settings.toggle_zl ? 1 : 0);
    fprintf(f, "guard_crouch = %d\n", g_settings.guard_crouch);
    fprintf(f, "guard_scope = %d\n", g_settings.guard_scope);
    fprintf(f, "toggle_zr = %d\n", g_settings.toggle_zr ? 1 : 0);
    fprintf(f, "toggle_sprint = %d\n", g_settings.toggle_sprint ? 1 : 0);
    fprintf(f, "menu_text_size = %d\n", g_settings.menu_text_size);
    fprintf(f, "old_ui = %d\n", g_settings.old_ui ? 1 : 0);
    fprintf(f, "menu_remember_pos = %d\n", g_settings.menu_remember_pos ? 1 : 0);
    fprintf(f, "haze = %d\n", g_settings.haze);
    if (g_settings.haze_low >= 0) fprintf(f, "haze_low = %d\n", g_settings.haze_low);  // (only when the player wrote it)
    fprintf(f, "volumetric_fog = %d\n", g_settings.volumetric_fog ? 1 : 0);
    fprintf(f, "bloom = %d\n", g_settings.bloom);
    fprintf(f, "depth_of_field = %d\n", g_settings.depth_of_field ? 1 : 0);
    fprintf(f, "map_zoom_blur = %d\n", g_settings.map_zoom_blur ? 1 : 0);
    fprintf(f, "menu_blur = %d\n", g_settings.menu_blur ? 1 : 0);
    fprintf(f, "cut_grass = %d\n", g_settings.cut_grass ? 1 : 0);
    fprintf(f, "wind_strength = %d\n", g_settings.wind_strength);
    fprintf(f, "ambient_occlusion = %d\n", g_settings.ambient_occlusion ? 1 : 0);
    fprintf(f, "finer_ao = %d\n", g_settings.finer_ao);
    fprintf(f, "debanding = %d\n", g_settings.debanding ? 1 : 0);
    fprintf(f, "vignette = %d\n", g_settings.vignette ? 1 : 0);
    fprintf(f, "film_grain = %d\n", g_settings.film_grain ? 1 : 0);
    fprintf(f, "contact_shadows = %d\n", g_settings.contact_shadows);
    fprintf(f, "local_lights = %d\nlight_shafts = %d\n", g_settings.local_lights ? 1 : 0, g_settings.light_shafts ? 1 : 0);
    fprintf(f, "grass = %d\n", g_settings.grass ? 1 : 0);
    fprintf(f, "grass_quads = %d\n", g_settings.grass_quads ? 1 : 0);
    int gd = g_settings.grass_distance;
    fprintf(f, "grass_distance = %s\n", k_grass_dist[gd >= 0 && gd < GRASS_DIST_COUNT ? gd : GRASS_DIST_FOLLOW]);
    fprintf(f, "lens_flare = %d\n", g_settings.lens_flare ? 1 : 0);
    fprintf(f, "tone_mapper = %d\n", g_settings.tone_mapper ? 1 : 0);
    fprintf(f, "fast_fma = %d\n", g_settings.fast_fma ? 1 : 0);
    fprintf(f, "colour_exposure = %.1f\n", g_settings.color_exposure / 10.0);
    fprintf(f, "colour_contrast = %d\n", g_settings.color_contrast);
    fprintf(f, "colour_saturation = %d\n", g_settings.color_saturation);
    fprintf(f, "colour_temperature = %d\n", g_settings.color_temperature);
    fprintf(f, "colour_tint = %d\n", g_settings.color_tint);
    {
        static const char *const kinds[LIGHT_KIND_COUNT] = {"lamp", "fire", "cycle"};
        for (int k = 0; k < LIGHT_KIND_COUNT; k++) {
            const int *lc = light_colour_fields(k);
            fprintf(f, "%s_colour = %d\n%s_hue = %d\n%s_saturation = %d\n%s_strength = %d\n", kinds[k], lc[0], kinds[k], lc[1],
                    kinds[k], lc[2], kinds[k], lc[3]);
        }
    }
    fprintf(f, "clarity = %s\n", look_id(g_settings.color_look));
    fprintf(f, "colour_lut = %s\n", g_settings.color_lut[0] ? g_settings.color_lut : "none");
    fprintf(f, "colour_lut_strength = %d\n", g_settings.color_lut_strength);
    int tl = g_settings.text_language, vl = g_settings.voice_language;
    fprintf(f, "text_language = %s\n", tl > 0 && tl < g_ntext_languages ? language_text_key(tl) : "auto");
    fprintf(f, "voice_language = %s\n", vl > 0 && vl < g_nvoice_languages ? g_voice_languages[vl].folder : "text");
    fprintf(f, "save_backups = %d\n", g_settings.save_backups);
    fprintf(f, "retain_manual_saves = %d\n", g_settings.retain_manual_saves);
    fprintf(f, "native_save_history = %d\n", g_settings.native_save_history);
    if (g_settings.game_files_dir[0]) fprintf(f, "game_files_dir = %s\n", g_settings.game_files_dir);
    if (g_settings.wrapper_cmd[0]) fprintf(f, "wrapper_cmd = %s\n", g_settings.wrapper_cmd);
    if (g_settings.save_dir[0]) fprintf(f, "save_dir = %s\n", g_settings.save_dir);
    fprintf(f, "stick_camera_speed = %d\n", g_settings.stick_cam_on);
    fprintf(f, "stick_camera_x = %d\n", g_settings.stick_cam_x);
    fprintf(f, "stick_camera_y = %d\n", g_settings.stick_cam_y);
    fprintf(f, "start_at_continue = %d\n", g_settings.auto_continue);
    fprintf(f, "loading_time = %d\n", g_settings.loading_time);
    fprintf(f, "game_over_continue = %d\n", g_settings.game_over_continue);
    fprintf(f, "more_armor = %d\n", closed.more_armor);
    int ts = g_settings.text_speed;
    fprintf(f, "text_speed = %s\n", k_text_speed[ts >= 0 && ts < TEXT_SPEED_COUNT ? ts : TEXT_SPEED_NORMAL]);
    fprintf(f, "menu_tip_seen = %d\n", g_settings.menu_tip_seen);
    fprintf(f, "camera_keep_stealth = %d\n", g_settings.camera_keep_stealth);
    if (g_settings.auto_level >= 0 && g_settings.auto_level < AQ_LEVELS) fprintf(f, "auto_level = %s\n", k_aq_level[g_settings.auto_level]);
    for (int i = 0; i < AQF_COUNT; i++)
        if (g_settings.by_hand & AQF_BIT(i)) fprintf(f, "set_by_hand = %s\n", k_aq_field[i]);
    bind_settings_save(f);
    fclose(f);
    return true;
}

// (settings.h GPRESET_*). The upscaler's mode counts only with an upscaler, and the ray tracing rows only with ray
// tracing on. Original is also the defaults above. The effects (Video > Advanced: bloom, depth of field, ambient
// occlusion, grass, lens flare, light shafts, lamp and torch light, tone mapper) are off in Potato, on in the rest.
// Ray tracing: Console RT the cheapest (shadows and water reflections, 1 ray, half size, near), High RT about half
// (with indirect light and lamp shadows, 1 ray, medium distance), Savage RT all of it (8 rays, full size, far).
typedef struct {
    int draw_distance, shadow_res;
    int bloom;
    bool depth_of_field, grass, lens_flare;
    int anisotropy, antialias;
    bool game_fxaa;
    int upscaler, upscale_quality;
    bool async_shaders;
    int render_scale;
    bool ambient_occlusion, light_shafts, local_lights, tone_mapper, fixed_lod;
    bool rt, rt_shadows, rt_reflections, rt_opaque, rt_indirect, rt_offscreen;
    int rt_samples, rt_resolution, rt_distance;
    bool rt_local;
} GPreset;
#define GP_ORIGINAL DRAWDIST_ORIGINAL, SHADOW_CONSOLE, 100, true, true, true, 1 /* 2x */, AA_OFF, true, UPSCALE_DEFAULT, \
                    UPQ_QUALITY, true, RSCALE_100, true, true, true, true, false
#define GP_HIGH DRAWDIST_MEDIUM, SHADOW_HIGH, 100, true, true, true, 3 /* 8x */, AA_SMAA, false, UPSCALE_DEFAULT, \
                UPQ_QUALITY, false, RSCALE_125, true, true, true, true, false
#define GP_SAVAGE DRAWDIST_HIGH, SHADOW_EXTREME, 100, true, true, true, 4 /* 16x */, AA_TAA_OR_SMAA, false, UPSCALE_DEFAULT, \
                  UPQ_QUALITY, false, RSCALE_100, true, true, true, true, false /* fixed high LOD: off (#1311) */
static const GPreset k_gpreset[GPRESET_COUNT] = {
    {DRAWDIST_POTATO, SHADOW_POTATO, 0, false, false, false, 0, AA_OFF, true, UPSCALE_SPATIAL, UPQ_DYNAMIC, true,
     RSCALE_50, false, false, false, false, false},
    {GP_ORIGINAL, false},
    {GP_HIGH, false},
    {GP_SAVAGE, false},
    // (ray tracing: shadows, reflections, opaque, indirect, off-screen; samples 0..3 = 1..8 rays, half/full size,
    //  near/medium/far; lamp and torch shadows. One ray a pixel but in Savage: the filter over the frames
    //  leaves it looking as four do, still and moving, for 6 ms less in a village at 1440p on an RTX 3060)
    {GP_ORIGINAL, true, true, true, false, false, false, 0, 0, 0, false},
    {GP_HIGH, true, true, true, false, true, false, 0, 0, 1, true},
    {GP_SAVAGE, true, true, true, true, true, true, 3, 1, 2, true},
    {DRAWDIST_ORIGINAL, SHADOW_CONSOLE, 100, true, true, true, 1 /* 2x */, AA_OFF, true, UPSCALE_SPATIAL, UPQ_ULTRA, true,
     RSCALE_100, true, true, true, true, false, false},
};
#undef GP_ORIGINAL
#undef GP_HIGH
#undef GP_SAVAGE
const char *const g_gpreset_names[GPRESET_COUNT] = {"Potato", "Original", "High", "Savage", "Console RT", "High RT",
                                                    "Savage RT", "PC Handheld"};

bool rtr_supported(void);  // (nvn/vulkan/raytrace.h: a graphics card with ray tracing)

// The offered presets in their rows' order: the four, the ray-traced three on a card that has it, PC Handheld on one.
// kind: -1 all of them; 0 those without ray tracing, 1 those with it (in game: the kind the game started with, #1363)
static int offered(int *out, int kind) {
    int n = 0;
    for (int i = 0; i < GPRESET_COUNT; i++) {
        if (graphics_preset_rt(i) ? !rtr_supported() : i == GPRESET_HANDHELD && !settings_handheld()) continue;
        if (kind >= 0 && graphics_preset_rt(i) != (kind != 0)) continue;
        out[n++] = i;
    }
    return n;
}

int graphics_preset_count(int kind) {
    int ids[GPRESET_COUNT];
    return offered(ids, kind);
}

int graphics_preset_id(int row, int kind) {
    int ids[GPRESET_COUNT], n = offered(ids, kind);
    return row >= 0 && row < n ? ids[row] : -1;
}

int graphics_preset_row(int preset, int kind) {
    int ids[GPRESET_COUNT], n = offered(ids, kind);
    for (int i = 0; i < n; i++)
        if (ids[i] == preset) return i;
    return -1;
}

static bool preset_matches_rt(const GPreset *k, bool rt) {
    if (g_settings.draw_distance != k->draw_distance || g_settings.shadow_res != k->shadow_res ||
        g_settings.bloom != k->bloom || g_settings.depth_of_field != k->depth_of_field || g_settings.grass != k->grass ||
        g_settings.lens_flare != k->lens_flare || g_settings.anisotropy != k->anisotropy ||
        g_settings.antialias != k->antialias || g_settings.game_fxaa != k->game_fxaa || g_settings.upscaler != k->upscaler ||
        (g_settings.upscaler != UPSCALE_OFF && g_settings.upscale_quality != k->upscale_quality) ||
        g_settings.async_shaders != k->async_shaders || g_settings.render_scale != k->render_scale ||
        g_settings.ambient_occlusion != k->ambient_occlusion || g_settings.light_shafts != k->light_shafts ||
        g_settings.local_lights != k->local_lights || g_settings.tone_mapper != k->tone_mapper ||
        g_settings.fixed_lod != k->fixed_lod || rt != k->rt)
        return false;
    return !k->rt || (g_settings.rt_shadows == k->rt_shadows && g_settings.rt_reflections == k->rt_reflections &&
                      g_settings.rt_opaque == k->rt_opaque && g_settings.rt_indirect == k->rt_indirect &&
                      g_settings.rt_offscreen == k->rt_offscreen && g_settings.rt_samples == k->rt_samples &&
                      g_settings.rt_resolution == k->rt_resolution && g_settings.rt_distance == k->rt_distance &&
                      g_settings.rt_local == k->rt_local);
}

static bool preset_matches(const GPreset *k) { return preset_matches_rt(k, g_settings.rt && rtr_supported()); }

// settings_load, a file older than settings_version 9 (see SETTINGS_VERSION). Whether the file is on a ray-traced
// profile as 0.7.2 had it: the profile of today but for its rays then, and without the lamp shadows' row. Whatever
// the card: the file says what its player chose.
static bool was_rt_preset(int id, int samples_then) {
    const GPreset *k = &k_gpreset[id];
    if (!g_settings.rt || g_settings.rt_samples != samples_then) return false;
    const int samples = g_settings.rt_samples;
    const bool local = g_settings.rt_local;
    g_settings.rt_samples = k->rt_samples, g_settings.rt_local = k->rt_local;
    const bool m = preset_matches_rt(k, true);
    g_settings.rt_samples = samples, g_settings.rt_local = local;
    return m;
}

static void settings_step_9(bool local_key) {
    if (was_rt_preset(GPRESET_CONSOLE_RT, 0)) {
        if (!local_key) g_settings.rt_local = false;
        LOG("[settings] %s: Console RT from an older version: lamp and torch shadows stay off\n", SETTINGS_FILE);
    } else if (was_rt_preset(GPRESET_HIGH_RT, 1)) {
        g_settings.rt_samples = 0;
        LOG("[settings] %s: High RT from an older version: rt_samples 1 -> 0 (the profile's now)\n", SETTINGS_FILE);
    } else if (g_settings.rt_samples == 2) {
        g_settings.rt_samples = 0;
        LOG("[settings] %s: from an older version: rt_samples 2 -> 0 (the new default)\n", SETTINGS_FILE);
    }
}


int graphics_preset_current(void) {
    int ids[GPRESET_COUNT], n = offered(ids, -1);
    for (int i = 0; i < n; i++)
        if (preset_matches(&k_gpreset[ids[i]])) return ids[i];
    return -1;
}

void graphics_preset_apply(int preset) {
    if (preset < 0 || preset >= GPRESET_COUNT) return;
    const GPreset *k = &k_gpreset[preset];
    g_settings.draw_distance = k->draw_distance;
    g_settings.shadow_res = k->shadow_res;
    g_settings.bloom = k->bloom;
    g_settings.depth_of_field = k->depth_of_field;
    g_settings.grass = k->grass;
    g_settings.lens_flare = k->lens_flare;
    g_settings.anisotropy = k->anisotropy;
    g_settings.antialias = k->antialias;
    g_settings.game_fxaa = k->game_fxaa;
    g_settings.upscaler = k->upscaler;
    if (g_settings.upscaler != UPSCALE_OFF) g_settings.upscale_quality = k->upscale_quality;
    g_settings.async_shaders = k->async_shaders;
    g_settings.render_scale = k->render_scale;
    g_settings.ambient_occlusion = k->ambient_occlusion;
    g_settings.light_shafts = k->light_shafts;
    g_settings.local_lights = k->local_lights;
    g_settings.tone_mapper = k->tone_mapper;
    g_settings.fixed_lod = k->fixed_lod;
    g_settings.rt = k->rt;  // (the ray tracing rows stay as they are under a preset without it)
    if (k->rt) {
        g_settings.rt_shadows = k->rt_shadows, g_settings.rt_reflections = k->rt_reflections;
        g_settings.rt_opaque = k->rt_opaque, g_settings.rt_indirect = k->rt_indirect;
        g_settings.rt_offscreen = k->rt_offscreen, g_settings.rt_samples = k->rt_samples;
        g_settings.rt_resolution = k->rt_resolution, g_settings.rt_distance = k->rt_distance;
        g_settings.rt_local = k->rt_local;
    }
    if (preset == GPRESET_HANDHELD) g_settings.sharpening = 7, g_settings.tex_lod_bias = TEX_LOD_SHARP;  // (the upscaled image's softness)
    if (preset == GPRESET_POTATO) g_settings.sharpening = 8;  // (AMD CAS 80%: FSR 1 from half the lines and Dynamic is soft)
    g_settings.auto_level = -1, g_settings.by_hand = 0;  // (one choice for all of them: none is set one by one any more)
    aq_seen = aq_read();
}

// ---- Automatic quality (settings.h auto_quality_*; the rules are in auto_quality_plan.h)
#define AQ_FIELDS(X)                                                                  \
    X(DRAW_DISTANCE, draw_distance, "draw_distance", "Draw distance")                 \
    X(SHADOWS, shadow_res, "shadow_resolution", "Shadow resolution")                  \
    X(BLOOM, bloom, "bloom", "Bloom")                                                 \
    X(DEPTH_OF_FIELD, depth_of_field, "depth_of_field", "Depth of field")             \
    X(GRASS, grass, "grass", "Grass")                                                 \
    X(LENS_FLARE, lens_flare, "lens_flare", "Lens flare")                             \
    X(ANISOTROPY, anisotropy, "anisotropy", "Anisotropic filtering")                  \
    X(ANTIALIAS, antialias, "antialias", "Anti-aliasing")                             \
    X(GAME_FXAA, game_fxaa, "game_fxaa", "Anti-aliasing")                             \
    X(UPSCALER, upscaler, "upscaler", "Upscaler")                                     \
    X(UPSCALE_QUALITY, upscale_quality, "upscaler_quality", "Upscaler mode")          \
    X(RENDER_SCALE, render_scale, "render_scale", "Render scale")                     \
    X(SHARPENING, sharpening, "sharpening", "Sharpening (AMD CAS)")                   \
    X(AMBIENT_OCCLUSION, ambient_occlusion, "ambient_occlusion", "Ambient occlusion") \
    X(LIGHT_SHAFTS, light_shafts, "light_shafts", "Light shafts")                     \
    X(LOCAL_LIGHTS, local_lights, "local_lights", "Lamp and torch light")             \
    X(TONE_MAPPER, tone_mapper, "tone_mapper", "Tone mapper")
#define X(f, member, key, title) [AQF_##f] = key,
static const char *const k_aq_field[AQF_COUNT] = {AQ_FIELDS(X)};
#undef X
#define X(f, member, key, title) [AQF_##f] = title,
const char *const g_auto_quality_titles[AQF_COUNT] = {AQ_FIELDS(X)};
#undef X

static AqSet aq_read(void) {
    AqSet s;
#define X(f, member, key, title) s.v[AQF_##f] = g_settings.member;
    AQ_FIELDS(X)
#undef X
    return s;
}

static void aq_write(const AqSet *s) {
#define X(f, member, key, title) g_settings.member = s->v[AQF_##f];
    AQ_FIELDS(X)
#undef X
    aq_seen = *s;
}

static void aq_levels(AqSet out[AQ_LEVELS]) {
    static const int preset[AQ_LEVELS] = {GPRESET_POTATO, GPRESET_ORIGINAL, GPRESET_ORIGINAL, GPRESET_HIGH, GPRESET_SAVAGE};
    for (int i = 0; i < AQ_LEVELS; i++) {
        const GPreset *k = &k_gpreset[preset[i]];
        out[i] = (AqSet){{[AQF_DRAW_DISTANCE] = k->draw_distance, [AQF_SHADOWS] = k->shadow_res, [AQF_BLOOM] = k->bloom,
                          [AQF_DEPTH_OF_FIELD] = k->depth_of_field, [AQF_GRASS] = k->grass, [AQF_LENS_FLARE] = k->lens_flare,
                          [AQF_ANISOTROPY] = k->anisotropy, [AQF_ANTIALIAS] = k->antialias, [AQF_GAME_FXAA] = k->game_fxaa,
                          [AQF_UPSCALER] = k->upscaler, [AQF_UPSCALE_QUALITY] = k->upscale_quality,
                          [AQF_RENDER_SCALE] = k->render_scale, [AQF_SHARPENING] = i == AQ_POTATO ? 8 : 0,
                          [AQF_AMBIENT_OCCLUSION] = k->ambient_occlusion, [AQF_LIGHT_SHAFTS] = k->light_shafts,
                          [AQF_LOCAL_LIGHTS] = k->local_lights, [AQF_TONE_MAPPER] = k->tone_mapper}};
    }
    out[AQ_ORIGINAL_DYNAMIC].v[AQF_UPSCALER] = UPSCALE_SPATIAL, out[AQ_ORIGINAL_DYNAMIC].v[AQF_UPSCALE_QUALITY] = UPQ_DYNAMIC;
}

// (DLSS, XeSS, FSR 3 and 4: with its mode, render scale and sharpening)
static uint32_t aq_locked(void) {
    return g_settings.upscaler != UPSCALE_OFF && g_settings.upscaler != UPSCALE_SPATIAL ? AQF_UPSCALING : 0;
}

static void aq_note_by_hand(void) {
    AqSet now = aq_read();
    g_settings.by_hand |= aq_differ(&now, &aq_seen);
    aq_seen = now;
}

int auto_quality_level(void) {
    AqSet now = aq_read(), levels[AQ_LEVELS];
    aq_levels(levels);
    return aq_nearest(&now, levels, AQ_LEVELS, aq_locked());
}

int auto_quality_shown(void) {
    AqSet now = aq_read(), levels[AQ_LEVELS];
    aq_levels(levels);
    const int l = g_settings.auto_level;
    // (the sharpening aside, as for the presets' names)
    return l >= 0 && l < AQ_LEVELS && !(aq_differ(&now, &levels[l]) & ~(aq_locked() | AQF_BIT(AQF_SHARPENING))) ? l : -1;
}

uint32_t auto_quality_same(bool all) {
    aq_note_by_hand();
    AqSet now = aq_read(), levels[AQ_LEVELS], got[AQ_LEVELS];
    aq_levels(levels);
    const int from = aq_nearest(&now, levels, AQ_LEVELS, aq_locked());
    uint32_t same = 0;
    for (int i = 0; i < AQ_LEVELS; i++) {
        got[i] = now;
        aq_apply(&got[i], &levels[i], aq_plan(&now, &levels[from], &levels[i], g_settings.by_hand, aq_locked(), all).change);
        if (i && !aq_differ(&got[i - 1], &got[i])) same |= 1u << (i - 1);
    }
    return same;
}

static struct { bool any; AqUndo set; int level; uint32_t by_hand; } aq_last;

uint32_t auto_quality_apply(int level, bool all, uint32_t *kept) {
    if (kept) *kept = 0;
    if (level < 0 || level >= AQ_LEVELS) return 0;
    aq_note_by_hand();
    AqSet now = aq_read(), levels[AQ_LEVELS];
    aq_levels(levels);
    AqPlan p = aq_plan(&now, &levels[aq_nearest(&now, levels, AQ_LEVELS, aq_locked())], &levels[level], g_settings.by_hand,
                       aq_locked(), all);
    aq_last.any = true, aq_last.level = g_settings.auto_level, aq_last.by_hand = g_settings.by_hand;
    aq_last.set = aq_apply(&now, &levels[level], p.change);
    aq_write(&now);
    g_settings.auto_level = level;
    if (all) g_settings.by_hand &= ~p.change;
    if (kept) *kept = p.kept;
    return p.change;
}

uint32_t auto_quality_undo(void) {
    if (!aq_last.any) return 0;
    aq_last.any = false;
    aq_note_by_hand();
    AqSet now = aq_read();
    uint32_t back = aq_undo(&now, &aq_last.set);
    aq_write(&now);
    g_settings.auto_level = aq_last.level;
    g_settings.by_hand |= aq_last.by_hand & back;
    return back;
}
