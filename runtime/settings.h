// User settings (savagewind.ini in the data root, runtime/paths.h), edited from the in-game menu.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Upscalers (Video > Upscaler; runtime/nvn/output_scale.c): Off renders at the window's size; the others render
// smaller by their quality mode's factor and scale up to the window. DLSS needs NVIDIA's DLLs, which the setup downloads.
enum { UPSCALE_OFF = 0, UPSCALE_METALFX = 1 /* macOS */, UPSCALE_FSR1 = 2 /* AMD FSR 1, Vulkan */,
       UPSCALE_FSR3 = 3 /* AMD FSR 3.1, Vulkan where built in (vulkan/fsr3.h) */,
       UPSCALE_DLSS = 4 /* NVIDIA DLSS: Windows and Linux x86-64, NVIDIA RTX, NVIDIA's libraries (vulkan/dlss.c) */,
       UPSCALE_FSR4 = 5 /* AMD FSR 4, Vulkan on Windows with AMD's DLLs and an AMD Radeon (vulkan/fsr_api.h) */,
       UPSCALE_XESS = 6 /* Intel XeSS, Vulkan on Windows with libxess.dll (vulkan/xess.h) */,
       UPSCALE_COUNT };
#ifdef SW_METAL
#define UPSCALE_SPATIAL UPSCALE_METALFX  // each OS's spatial upscaler
#define UPSCALE_FSR3_OR_SPATIAL UPSCALE_METALFX  // (a settings file from another OS)
#define UPSCALE_FSR4_OR_SPATIAL UPSCALE_METALFX
#define UPSCALE_XESS_OR_SPATIAL UPSCALE_METALFX
#define UPSCALE_DEFAULT UPSCALE_METALFX  // (Metal has no internal resolution yet: MetalFX scales the image to the window)
#else
#define UPSCALE_SPATIAL UPSCALE_FSR1
#define UPSCALE_FSR3_OR_SPATIAL UPSCALE_FSR3
#define UPSCALE_FSR4_OR_SPATIAL UPSCALE_FSR4  // (without FSR 4 on this PC: vulkan/device.c moves it to FSR 3 or 1)
#define UPSCALE_XESS_OR_SPATIAL UPSCALE_XESS  // (without libxess.dll on this PC: device.c moves it to FSR 3 or 1)
#define UPSCALE_DEFAULT UPSCALE_OFF      // the 3D image at the window's resolution
#endif
// quality modes, AMD's scale factors (per axis): Ultra Quality 1.3, Quality 1.5, Balanced 1.7, Performance 2.0,
// Ultra Performance 3.0, Native 1.0 (FSR 3 / FSR 4). Dynamic is the frame-rate-following mode: it is only offered
// while Video > Advanced > Dynamic resolution is on (one setting, two shapes - see nvn/output_scale.c).
enum { UPQ_ULTRA = 0, UPQ_QUALITY = 1, UPQ_BALANCED = 2, UPQ_PERFORMANCE = 3, UPQ_ULTRA_PERFORMANCE = 4,
       UPQ_NATIVE = 5, UPQ_DYNAMIC = 6, UPQ_COUNT };
enum { DLSS_PRESET_OPT_AUTO = 0, DLSS_PRESET_OPT_E = 1, DLSS_PRESET_OPT_K = 2, DLSS_PRESET_OPT_COUNT };
// TAA (Vulkan): the game's own motion vectors (vulkan/mvec.c) and a jittered camera (output_scale.c rt_jitter_on)
// blend each frame with the ones before it (vulkan/exec.c mvec_taa)
enum { AA_OFF = 0, AA_SMAA = 1, AA_TAA = 2 };
// Video > Anti-aliasing's row: the game's own FXAA (game_fxaa) is one of its choices, never on with SMAA or TAA
enum { AA_ROW_OFF, AA_ROW_FXAA, AA_ROW_SMAA, AA_ROW_TAA, AA_ROW_COUNT };
int settings_aa_row(void);
void settings_aa_row_set(int row);
// Video > Render scale: 50%, 75%, 100% (the window's size), 125%, 150%, 200%
enum { RSCALE_50 = 0, RSCALE_75 = 1, RSCALE_100 = 2, RSCALE_125 = 3, RSCALE_150 = 4, RSCALE_200 = 5, RSCALE_COUNT };
#ifdef SW_METAL
#define AA_TAA_OR_SMAA AA_SMAA
#else
#define AA_TAA_OR_SMAA AA_TAA
#endif
// Shadow resolution (Video > Shadow resolution; runtime/nvn/output_scale.c shadow_map_size): the sun's shadow maps at
// the console's size (BOTW: 896 x 896) or made bigger, for sharper shadows at some GPU time.
enum { SHADOW_CONSOLE = 0, SHADOW_HIGH = 1 /* 2048 */, SHADOW_ULTRA = 2 /* 4096 */, SHADOW_EXTREME = 3 /* 8192 */,
       SHADOW_POTATO = 4 /* 448 */, SHADOW_COUNT };
enum { PERF_OFF = 0, PERF_FPS = 1, PERF_FULL = 2 };
// Frame rate (Video > Frame rate; runtime/hle/framepace.c): frames per second, 0 = no limit. The game's clock is the
// same at every rate. The console runs the game at 30.
#define FPS_DEFAULT 60
#define FPS_CHOICES {0, 30, 40, 60, 72, 80, 90, 120, 144, 165, 240, 360}
// PC handhelds (settings_handheld): 40 for a screen at 40 or 80 Hz, 45 at 90 Hz; no Off, no Match display. Their
// faster screens add their own rates (#712: 90 on a Steam Deck OLED, 120 on a ROG Ally, 144 on a Legion Go): those of
// FPS_CHOICES_HANDHELD_FAST up to the screen's refresh rate, all of them while it isn't known yet.
#define FPS_CHOICES_HANDHELD {30, 40, 45, 60}
#define FPS_CHOICES_HANDHELD_FAST {72, 90, 120, 144}
#define FPS_CHOICES_MAX 12
int fps_choices(const int **list);  // this machine's frame rates (FPS_CHOICES, or FPS_CHOICES_HANDHELD): their count
// VSync (Video > VSync; runtime/nvn/vulkan/device.c picks the present mode): On waits for the display (FIFO; with
// G-SYNC / FreeSync the display waits for the game instead), Fast shows the newest frame at each refresh (MAILBOX),
// Adaptive is On but shows a late frame at once (FIFO_RELAXED), Off shows each frame at once (IMMEDIATE). With On and
// Adaptive the frame rate stays at most the display's refresh rate (runtime/hle/framepace.c).
enum { VSYNC_ON = 0, VSYNC_FAST = 1, VSYNC_ADAPTIVE = 2, VSYNC_OFF = 3, VSYNC_COUNT };
#define VSYNC_DEFAULT VSYNC_FAST
// Video > HDR: Auto presents in HDR10 while Windows HDR is on for the window's monitor, On always (where the display
// takes it), Off never (an SDR picture, which Windows shows dim and dull while its HDR is on)
enum { HDR_AUTO = 0, HDR_ON = 1, HDR_OFF = 2, HDR_COUNT };
enum { SPARSE_HEAP_AUTO = 0, SPARSE_HEAP_ON = 1, SPARSE_HEAP_OFF = 2, SPARSE_HEAP_COUNT };
// Video > Scene copies (vulkan/exec.c resolve_feedback): on graphics cards without Vulkan feedback loops, how often the
// copy of the 3D image that water, waterfalls, rain and glass refract is made again. Fast: once a frame for each effect
// that reads it; Exact: after every later pass that drew into it (#848), many more copies; Automatic: Fast.
enum { SCENE_COPIES_AUTO = 0, SCENE_COPIES_FAST = 1, SCENE_COPIES_EXACT = 2, SCENE_COPIES_COUNT };

// Video > Frame generation: a frame made between each two the game draws, by AMD FSR 3 (vulkan/framegen.cpp) or
// NVIDIA DLSS Frame Generation (vulkan/dlss.c: RTX 40 and later; Windows downloads its library)
enum { FG_OFF = 0, FG_FSR3 = 1, FG_DLSS = 2, FG_COUNT };
// Video > Frame generation multiplier: the frames on screen for each the game draws (DLSS: 2x, 3x, 4x where the GPU
// makes that many; FSR 3: 2x)
#define FG_MULT_MIN 2
#define FG_MULT_MAX 4
// Video > NVIDIA Reflex (vulkan/reflex.c, VK_NV_low_latency2): the driver's low latency mode; Boost also keeps the
// GPU's clocks up
enum { REFLEX_OFF = 0, REFLEX_ON = 1, REFLEX_BOOST = 2, REFLEX_COUNT };
// Video > Fullscreen mode (runtime/window_size.c winsize_apply): Automatic is borderless at the desktop's size and the
// display's own mode at any other size it has; Borderless never changes the display's mode (another size is scaled to
// the screen); Exclusive always uses a display mode (the desktop's size too, at its highest refresh rate)
enum { FSMODE_AUTO = 0, FSMODE_BORDERLESS = 1, FSMODE_EXCLUSIVE = 2, FSMODE_COUNT };
// Texture LOD bias (Video > Texture sharpness): pulls forward mipmaps for sharper ground/object textures.
enum { TEX_LOD_DEFAULT = 0, TEX_LOD_SHARP = 1, TEX_LOD_SHARPER = 2, TEX_LOD_ULTRA = 3, TEX_LOD_COUNT };

// Audio > Audio output (runtime/services/audio.c): Stereo mixes the game's 6 channels (FL, FR, FC, LFE, BL, BR) down
// to 2; Surround 5.1 sends all 6 channels to the audio device; 3D Headphones mixes the 6 channels to stereo with
// binaural head-shadow and ear-delay cues for headphones.
enum { AUDIO_OUT_STEREO = 0, AUDIO_OUT_SURROUND_51 = 1, AUDIO_OUT_HEADPHONES_3D = 2, AUDIO_OUT_COUNT };
// The start screen's background, when there is no splash.jpg / .png of the player's in the data folder
enum { START_PICTURE_ART, START_PICTURE_SCREENSHOT, START_PICTURE_SAVE, START_PICTURE_COUNT };

// Gameplay > Dialogue text speed (runtime/pc_cursor.c): speed at which dialogue text appears during conversations
enum { TEXT_SPEED_NORMAL = 0, TEXT_SPEED_FAST = 1, TEXT_SPEED_INSTANT = 2, TEXT_SPEED_COUNT = 3 };
enum { DAY_CYCLE_DEFAULT = 1, DAY_CYCLE_MAX = 4 };
enum { FORECAST_NORMAL, FORECAST_LESS, FORECAST_MORE, FORECAST_NEVER, FORECAST_ALWAYS, FORECAST_FREQUENCY_COUNT };
enum { FORECAST_REFRESH_PENDING = 1u << 16 };
enum { RAIN_NORMAL, RAIN_LIGHTER, RAIN_HEAVIER, RAIN_INTENSITY_COUNT };

// Video > Finer ambient occlusion (vulkan/exec.c scene_post): the size it is worked out at. Full size is 1, what the
// settings file held when this was a switch.
enum { FINER_AO_OFF = 0, FINER_AO_FULL = 1, FINER_AO_HALF = 2, FINER_AO_COUNT };

// Video > Stars (maxwell/translate.c maxwell_stars): the game's own, then brighter and bigger
enum { STARS_ORIGINAL, STARS_BRIGHT, STARS_BRIGHTER, STARS_BRIGHTEST, STARS_COUNT };

// Tilink Beats' playlist until the player sets another (Options > Audio > Tilink Beats)
#define TILINKBEATS_DEFAULT_PLAYLIST "https://music.youtube.com/playlist?list=PLV0c9yRz6Qq0"

typedef struct {
    bool fullscreen;
    int fullscreen_mode;     // FSMODE_*
    // Video > Monitor (runtime/window_size.c): 0 the window's own (where it is; the primary display at start), n the
    // n-th display connected; display_name is its name, which finds it again when the displays come in another order
    int display;
    char display_name[64];
    int window_w, window_h;  // Video > Window size, pixels (0: not chosen; runtime/window_size.c)
    // Savage Wind Configuration's own window as it was left (points; 0: never resized), and whether it was maximized
    int config_w, config_h;
    bool config_max;
    int upscaler;        // UPSCALE_*: Off (render at the window's size), or render smaller and scale up
    int upscale_quality; // UPQ_*: the upscaler's mode (how much smaller it renders)
    int dlss_preset;     // DLSS_PRESET_OPT_*: Auto (E on RTX 20/30, K on RTX 40+), CNN (E), Transformer (K)
    int antialias;       // AA_*: anti-aliasing of the game image before it is scaled to the window
    bool game_fxaa;      // the game's own FXAA, in its scene -> final image composite (vulkan/exec.c fxaa_patch)
    bool wet_fix;        // Video > Wet grass fix: tames the white glare of rain in sunshine (maxwell/translate.c maxwell_wet_lighting)
    // Video > Ray tracing (nvn/vulkan/raytrace.c). rt and the two effects: from the next start, as the game's passes'
    // translations are made then; the samples and the distance at once
    bool rt, rt_shadows, rt_reflections;
    bool rt_offscreen;   // the reflections' colour cache: what is off screen is reflected too (170 MB of video memory)
    int rt_samples;      // the shadows' and the reflections' rays a pixel: 0..3 = 1, 2, 4, 8
    int rt_distance;     // how far from the camera the effects are traced: 0 near (100 m), 1 medium (300 m), 2 far (all)
    bool rt_opaque;      // reflections added on the materials the game gives none (metal gear, shiny surfaces): next start
    int rt_resolution;   // the reflections traced at 0 half the scene's size each way, 1 its full size: next start
    bool rt_indirect;    // ray-traced indirect light: the light nearby surfaces send back (next start)
    bool rt_local;       // ray traced shadows for the light of lamps, torches and fires (next start)
    bool rt_ao;          // ray-traced ambient occlusion, from the indirect light's rays (turning it on: next start)
    int stars;           // STARS_*: the night sky's stars, brighter and bigger (maxwell/translate.c maxwell_stars)
    int render_scale;    // 50%, 75%, 100% (RSCALE_100: the window's size), 125%, 150%, 200% (nvn/output_scale.c)
    int anisotropy;      // texture filtering: 0 the game's own, 1..4 = 2x, 4x, 8x, 16x (vulkan/textures.c)
    int tex_lod_bias;    // TEX_LOD_*: texture LOD bias, 0 = default (0.0), 1 = sharp (-0.5), 2 = sharper (-1.0)
    int sharpening;      // AMD CAS sharpening of the 3D image, 0 (off) .. 10 (100%) (vulkan/exec.c scene_post)
    int frame_gen;       // FG_*: frame generation, a frame made between each two the game draws
    int frame_gen_mult;  // FG_MULT_MIN..FG_MULT_MAX: frames on screen for each drawn (DLSS's multi frame generation)
    int fg_base_fps;     // 0: Automatic (target / (1 + fg)), else max internal game FPS while frame generation is on
    int reflex;          // REFLEX_*: NVIDIA Reflex, Off by default (it can cost smoothness, most with frame generation)
    float volume;        // master volume, 1 = 100%
    int audio_output;    // AUDIO_OUT_*: Stereo, Surround 5.1, or 3D Headphones
    bool reverb;         // room reverb effect
    bool movie_audio;
    bool mute_unfocused; // mute audio while the window is in the background or minimized
    int shrine_sensor_volume; // Sheikah sensor volume: 0% (mute) .. 100% (normal)
    int music_volume;         // the game's music: 0% (off) .. 100% (normal); effects and voices keep theirs (music_volume.c)
    int voice_volume;         // the game's voice clips: 0% (off) .. 100% (normal) (music_volume.c)
    int sfx_volume;           // the game's sound effects: 0% (off) .. 100% (normal) (music_volume.c)
    // Tilink Beats, the Master Cycle Zero's radio (runtime/tilinkbeats.c): every station is off until the player turns it on
    bool tilinkbeats_fm;           // Hyrule FM: the game's own music, shuffled, from the player's game files
    bool tilinkbeats_ytm;          // YouTube Music: the player's own app window, started and controlled from the game
    bool compendium_default_pictures;  // the Compendium shows the game's pictures in place of the player's (services/fs.c)
    bool sensor_shrines_too;       // Sensor+ also reacts to shrines while set to something else (korok_sensor.c)
    bool tilinkbeats_files;        // My Music: the player's own files, from the music folder next to savagewind.ini
    bool tilinkbeats_list;       // Tilink Beats: the playlist below, in YouTube Music (needs tilinkbeats_ytm)
    char tilinkbeats_playlist[256]; // Tilink Beats' playlist link (a music.youtube.com playlist)
    bool tilinkbeats_on_foot;      // the radio keeps playing after Link gets off the cycle
    int tilinkbeats_volume;        // Hyrule FM's volume, percent of the game's volume
    char amiibo_reader[128]; // the figure on the virtual reader: its dump as "<series>/<name>" ("": none; runtime/amiibo.h)
    bool unlimited_amiibo;   // the once-a-day limit per figure doesn't apply (the figure keeps its own UID)
    int perf_overlay;    // PERF_*: the performance overlay (F10 cycles it)
    int fps_limit;       // frame rate, frames per second (FPS_CHOICES; 0: no limit)
    bool fps_display;    // Frame rate > Match display: fps_limit follows the display (settings_fps_for_display)
    int vsync;           // VSYNC_*
    bool rumble;         // controller vibration
    int rumble_strength; // vibration intensity percent: 10..100 (default 100)
    bool dualsense_haptics;  // the game's HD rumble on a wired DualSense's own actuators (hle/dualsense_haptics.c)
    int dualsense_speaker_mode;    // DS_SPEAKER_*: Off (default), Layered, or Focused (hle/dualsense_speaker.c)
    int dualsense_speaker_volume;  // DualSense speaker loudness percent: 10..100 (default 50)
    int dualsense_speaker_main;    // how loud the handheld cues stay on the main speakers, 0..100 %; -1: as the mode has it
    bool adaptive_triggers;  // a DualSense's trigger gets heavier while it draws the bow (hle/vibration.c)
    bool dualsense_lightbar; // colour a DualSense / DualShock 4 lightbar by Link's health (hle/vibration.c)
    bool freecam_sticks; // both stick clicks together turn the free camera on and off (hle/input.c)
    bool guide_menu_button; // controller's Guide / Home button opens the Savage Wind menu (ui/menu.mm)
    bool pause_on_pad_loss;    // Controls: the pause menu opens when the controller in use disconnects (hle/input.c)
    bool controller_unfocused; // Controls: the controller keeps working with the window in the background (hle/input.c)
    int input_source;          // INPUT_SOURCE_*: which input devices reach the game (hle/input.c)
    int gpu;             // Vulkan adapter index from the startup log; -1: automatic (restart required)
    bool quick_replace_chests;  // native full-inventory replacement when opening chests (1.9.0)
    bool equip_armor_sets;     // offer Equip Set in the armor inventory
    bool quick_replace_ground;  // native full-inventory replacement for loose/ground equipment (1.9.0)
    int day_cycle_length; // multiple of the original 24-minute day/night cycle
    int rain_frequency, storm_frequency;  // FORECAST_*
    int rain_intensity;                   // RAIN_*
    bool show_durability;  // the inventory and Quick Replace open with equipment durability numbers (pc_cursor.c); a button flips them
    bool quick_drop;      // native dropping from the quick equipment selector
    bool champion_staged_recharge; // recharge champion abilities one charge at a time right after use
    bool quick_sort;      // native sorting in the quick equipment selector
    bool menu_wrap;      // the game's menus wrap around: past the last button to the first (runtime/menu_wrap.c)
    // (these two and button_layout have no row of their own: Controls > Confirm button reads them, runtime/confirm_button.h)
    bool menu_xbox_ab;   // use bottom button (Xbox A) to confirm and right button (Xbox B) to go back in Savage Wind menus
    bool game_menu_swap_ab; // swap A and B controller buttons inside the game's own menus and title screen
    bool prompts_follow; // in play the button prompts follow the per-action bindings, the rune's in its button's corner
                         // (runtime/nvn/glyphs.c resolve_face)
    bool discord_rpc;     // Options > Gameplay: the player's Discord status shows where they are in the game
                          // (Windows; talks to the Discord app's local pipe only, never the network; off by default)
    char discord_app_id[32];  // optional custom Discord application id ("" uses SAVAGEWIND_DISCORD_DEFAULT_APP_ID)
    bool album_hq_export; // Options > Gameplay: save a full-resolution PNG copy in screenshots/album/ on Camera Rune capture
    bool achievements;    // Options > Gameplay: track achievements as you play, show unlock pop-ups, and grant their item rewards (off by default)
    int ach_popup_style;  // ACH_POPUP_*: notification popup visual style, or none (achievements_ui.mm)
    bool ach_progress_popups;  // show incremental progress pop-ups for multi-step achievements (achievements_ui.mm)
    bool manual_reward_claim;  // claim unlocked achievement rewards manually from the Achievements tab (achievements_rewards.c)
    bool achievement_rewards; // Options > Gameplay > Achievement rewards: some achievements reward the player.
    bool autosave_achievements; // Options > Gameplay > Autosave after an achievement (achievements_autosave.c, #1275)
    bool ach_report;            // Options > Gameplay > Report to RecompLauncher (achievements_report.c, #1662)
    bool ach_pause_on_cheats;   // Options > Gameplay > Pause achievements when cheats are used (#1561)
    bool dpad_move;      // the d-pad (and arrow keys) also act as the left stick while it is at rest
    bool stick_cam_on;   // Controls > Controller camera speed: stick_cam_x and _y apply (off: the game's own speed)
    int stick_cam_x, stick_cam_y;  // the right stick's camera speed, left and right / up and down, percent of the game's
    bool menu_stick_debounce;  // ignore horizontal right-stick rebound in menus
    float stick_deadzone[2];  // left, right stick: a controller's stick reads 0 within this much of full tilt (radial)
    int rstick_rotation;      // RSTICK_ROT_*: rotate right analog stick input in 90-degree steps (hle/input.c)
    bool pc_bow;         // Mouse bow aiming: right button held aims the bow, a left click fires (runtime/pc_bow.h)
    bool mouse_camera;   // the mouse turns the camera (right stick); the cursor is held in the window while playing
    bool pc_cursor;      // mouse pointer in menus, inventory, quick selectors and the map
    bool custom_cursor;  // Controls > Mouse: Sheikah arrow cursor in place of the system cursor (sheikah_cursor.c)
    float mouse_sens;    // mouse camera speed, 1 = 100% (default MOUSE_SENS_DEFAULT)
    float mouse_sens_y;  // vertical mouse camera speed, a fraction of mouse_sens (1: the same as horizontal)
    bool mouse_invert_y; // mouse up looks down
    bool pc_gyro;        // keyboard gyro only during shrine apparatus interaction
    bool gyro_scene;     // left-drag rotation during a shrine apparatus interaction
    float motion_sens;   // motion controls: how far turning the controller turns the aim, 1 = 100%
    int motion_invert;   // MOTION_INVERT_* bits: turning the controller up / down, left / right goes the other way
    float motion_sens_y; // vertical motion aiming, a fraction of motion_sens (1: the same as horizontal)
    float shrine_stick_sens;  // the sticks tilting a shrine apparatus (motion.c motion_dualstick), 1 = 100 degrees a second (#1383)
    int shrine_stick_invert;  // MOTION_INVERT_* bits for those sticks: up / down, left / right the other way (#1383)
    int motion_source;   // MOTION_SOURCE_*: where the motion comes from (Automatic: the controller, then the fallbacks)
    bool motion_lean;    // leaning the controller left / right (a steering wheel) also turns the aim
    char motion_dsu_axes[32];  // DSU server axes as the game takes them ("pitch yaw roll"; a name per slot, - flips it)
    int button_icons;    // ICONS_*: the game's button prompts show this device's buttons (Automatic: the one in use;
                         // Keyboard or a controller's: always those, whatever is in use, #1770)
    int button_layout;   // BUTTON_LAYOUT_*: where A, B, X and Y sit on the HUD's four-button diamond (Automatic: bindings)
    bool async_shaders;  // draw on while new shaders compile (no stutter; what needs them is skipped meanwhile; on by
                         // default since settings_version 4; off: every draw waits for its shaders, as before)
    bool precompile_shaders;  // setting the game files up also precompiles every shader (runtime/nvn/precompile.h)
    bool dlss_download;       // ... and downloads NVIDIA's DLSS libraries on PCs with an NVIDIA driver (dlss_fetch.h)
    bool xess_download;      // after a setup, Intel's XeSS library is downloaded (runtime/xess_fetch.h)
    bool start_in_config;     // Windows releases: a plain start opens Savage Wind Configuration first
    int start_picture;        // the start screen's background (ui/splash.mm): START_PICTURE_*
    bool boot_picture;        // that picture while the game loads (vulkan/device.c boot_splash_start); off: black
    bool check_updates;       // Savage Wind Configuration asks SW Update if there is a new version
    int update_channel;       // which builds SW Update offers: 0 the build's own, 1 stable, 2 nightly (update_core.h UcChannel)
    bool companion_apps;      // the read-only companion socket for map and tracker apps (control_companion_start); off
    bool swmm_mods;           // Play loads the mods SWMM+ deployed (runtime/ui/launcher.mm); on
    int game_memory_mb;  // the game's heap in MB, for HD texture packs (0: the game's own 3120; On 6144; Maximum 8192,
                         // where the PC can: runtime/game_memory.h), read at start (runtime/kernel.c kernel_memory_setup)
    int shadow_res;      // SHADOW_*: shadow maps at the console's size, bigger, or (Potato) smaller
    int sharper_menus;   // the menus' one-channel textures enlarged this many times (2 or 4; 0: off), runtime/nvn/text_upscale.c
    int sharper_text;    // the game's font sheets enlarged this many times (2 or 4; 0: off), runtime/nvn/text_upscale.c
    bool wide_view;      // a window that isn't 16:9 shows more of the world instead of bars (runtime/nvn/output_scale.c)
    bool hud_edges;      // on windows taller than 16:9 with wide_view, anchor HUD to the window edges
    bool cutscenes_16_9; // keep in-engine cutscenes at 16:9 with bars on wider or taller windows (#838)
    int hdr;             // HDR_* (runtime/nvn/vulkan/device.c hdr_*)
    int hdr_white;       // nits of SDR white in HDR (0: what Windows gives SDR content on that monitor)
    int hdr_peak_nits;   // peak: scene roll-off and final cap for every element (0: not set yet; first start reads ICC)
    int hdr_game_nits;   // the 3D scene's white (0: 203)
    int hdr_ui_nits;     // the HUD and menu white (0: hdr_game_nits; default 203)
    int hdr_hue;         // highlight hue/purity transfer, percent (0: off, 70: RenoDX BOTW default)
    int hdr_blowout;     // SDR blowout: the transfer's purity strength, percent (65: RenoDX BOTW default)
    int hdr_sdr_blend;   // extended-curve pivot, percent of scene white (18: RenoDX BOTW default)
    int hdr_vanilla_saturation;  // the game's own saturation grade, percent (100: the game's look)
    int hdr_bloom;       // HDR bloom strength, percent (100: the game's bloom, 0: none)
    int hdr_clamp;       // 0: BT.709, 1: BT.2020 (the negative clamp after the grade)
    int hdr_tonemapper;  // 0: Vanilla (the game's own tonemap), 1: RenoDX PsychoV (the BOTW mod's "RenoDRT")
    int hdr_exposure;    // PsychoV exposure, percent (100: neutral)
    int hdr_highlights;  // PsychoV highlights, 0..100 (50: neutral)
    int hdr_shadows;     // PsychoV shadows, 0..100 (50: neutral)
    int hdr_contrast;    // PsychoV contrast, 0..100 (50: neutral)
    int hdr_saturation;  // PsychoV saturation, 0..100 (50: neutral)
    int hdr_highlight_saturation;  // PsychoV highlight saturation, 0..100 (50: neutral)
    int hdr_flare;       // PsychoV flare/glare compensation, 0..100 (0: neutral)
    int hdr_gamma;       // the mod's ToneMapGammaCorrection: 0 none, 1 2.2, 2 BT.1886 (2.4)
    // Video > HDR preset 1..3 (the whole HDR look, as the mod's presets are): tonemapper, exposure, highlights,
    // shadows, contrast, saturation, highlight saturation, flare, hue, blowout, SDR blend, vanilla saturation,
    // bloom, clamp, peak, game, UI, gamma.
    int hdr_look[3][18];
    int hdr_preset;      // 0 Preset Off, 1..3 the selected slot; 4 is only returned by hdr_look_current (Custom, not stored)
    int hdr_clip_nits;   // legacy, ignored: the final cap is always hdr_peak_nits
    int sparse_heap;     // SPARSE_HEAP_*: guest heap backing (Windows Vulkan; applied on next start)
    int scene_copies;    // SCENE_COPIES_*: refraction copies without feedback loops (vulkan/exec.c; at once)
    int fov;             // field of view in play, percent of the game's own (FOV_CHOICES)
    bool handheld_setup; // a PC handheld's own settings were taken once (settings_load)
    int hud_size;        // the HUD's size in play, percent of the game's own (HUD_SIZE_CHOICES, runtime/nvn/hud_scale.h)
    bool dynamic_hud;    // hide the HUD while exploring; show it for 5 s when Link takes damage (vulkan/exec.c)
    bool hud_hide_hearts;     // selectively hide HUD elements (ui_layout.c)
    bool hud_hide_stamina;
    bool hud_hide_abilities;
    bool hud_hide_minimap;
    bool hud_hide_sensors;
    bool hud_hide_enemy_bars;
    bool hud_hide_awareness;
    bool hud_hide_prompts;
    bool hud_hide_master_mode;  // Master Mode's triforce emblem (MainScreen_00 N_ProMode_00, #1391)
    bool transparent_gfx_menu;  // keep the game visible behind the F1 menu on the Video page (ui/menu.mm)
    int menu_speed;      // menu cursor and UI animation speed, percent (MENU_SPEED_CHOICES, runtime/hle/framepace.c)
    int draw_distance;   // DRAWDIST_*: how far placed actors are kept (runtime/draw_distance.c)
    int haze;            // the air's haze, percent of the game's (services/fs.c haze_patch; from the next start)
    int haze_low;           // savagewind.ini only (#915): a haze below the menu's 75 %, 0-74 (the sky turns teal); -1 unset
    bool volumetric_fog;    // a haze by distance and height in the colours of the game's sky and sun (vulkan/exec.c, off by default)
    int bloom;              // the glow around bright light, percent (off: 0; 100: the game's bloom; 0-200)
    bool depth_of_field;    // the distance blur over far pixels (off: its draw is skipped: vulkan/exec.c)
    bool ambient_occlusion; // quarter-res HBAO contact shadows (off: AO + blur cleared to 1.0: vulkan/exec.c)
    int finer_ao;           // screen-space horizon-based AO (GTAO) over scene depth (FINER_AO_*, vulkan/exec.c, off by default)
    bool debanding;         // 3D-scene spatial debanding + subtle dither (vulkan/exec.c, off by default)
    bool vignette;          // subtle radial edge darkening on the 3D scene (vulkan/exec.c, off by default)
    bool film_grain;        // subtle animated luminance-weighted film grain on the 3D scene (vulkan/exec.c, off by default)
    int contact_shadows;    // sun contact shadows after the lighting, percent strength 0-100 (0: off; vulkan/contact.c)
    bool local_lights;      // the light of lamps, torches and fires on their surroundings (off: skipped: vulkan/exec.c)
    bool light_shafts;      // beams of light through trees and openings (off: skipped: vulkan/exec.c)
    bool map_zoom_blur;  // the blur the world map lays over itself as it opens and after each zoom (off: its blend
                         // draws are skipped: vulkan/exec.c)
    bool menu_blur;      // the blur over the world behind the quick menus of weapons, shields, bows and runes (off: its blend
                         // draw is skipped: vulkan/exec.c menu_blur_held)
    bool grass;          // grass blades and crossed quads (off: draw_distance.c hides both layers)
    bool cut_grass;      // weapons, bombs and the like cut the grass (off: it stays standing: draw_distance.c rt_grass_cut)
    int wind_strength;   // percent: how strongly hair, clothes, grass and trees move with the wind (100: the game's; wind.c)
    bool grass_quads;    // distant ground-cover layer (crossed quads; off: keeps near grass blades only)
    bool fixed_lod;      // (Fixed high LOD, removed: always false; the presets still list it)
    int grass_distance;  // GRASS_DIST_*: independent grass draw distance (0: follow draw_distance)
    bool lens_flare;     // sun glare / lens flare (off: vulkan/exec.c report_is_sun: the sun occlusion query says 0)
    bool tone_mapper;    // filmic tone mapping and colour grade (off: vulkan/hdr.c passes linear scene + bloom through)
    bool fast_fma;       // CPUs without FMA instructions (gamelib_compat): the game's fused multiply-adds rounded twice,
                         // faster (simd.h simd_fma_unfused); off: exact, as the console
    // Video > Colour (runtime/color_grade.h): 0 everywhere and no LUT = the game's own colours (nothing runs)
    int color_exposure;      // tenths of an EV, -20..20
    int color_contrast;      // percent, -50..50
    int color_saturation;    // percent, -100..100 (-100: black and white)
    int color_temperature;   // -100 (cooler, blue) .. 100 (warmer, orange)
    int color_tint;          // -100 (green) .. 100 (magenta)
    int color_look;          // looks.h look_index(): 0 Off (the game's own tone map); in the ini by its name
    char color_lut[128];     // color_lut_id(): "" none, "sw:<file>" shipped, "<file>" the player's luts/ folder
    int color_lut_strength;  // percent, 0..100
    bool color_lut_set;      // the ini names a LUT (or none): the player chose; the first setup offers COLOR_LUT_RECOMMENDED
    // Video > Colour > Light colours (runtime/light_colour.h): a kind's four fields stay in this order. colour: 0 the
    // game's own, 1.. a ready colour, the last Custom (hue 0..355, saturation 0..200 percent); strength 25..300 percent
    int lamp_colour, lamp_hue, lamp_saturation, lamp_strength;      // lamps and lanterns
    int fire_colour, fire_hue, fire_saturation, fire_strength;      // torches, campfires, cooking fires
    int cycle_colour, cycle_hue, cycle_saturation, cycle_strength;  // the Master Cycle Zero's headlight
    unsigned game_options_first;  // the game's own options set before there is an option.sav (game_flags.c), 0: none
    char look_head[64], look_upper[64], look_lower[64];  // Gameplay > Armor look: the armor's actor, "" as worn
    int outline_enemies;         // Options > Accessibility > Outlines: 0 off, or their colour (nvn/vulkan/exec.c outline_pass)
    int outline_items;           // ... of things to pick up: the same
    int outline_width;           // ... pixels of a 1080-line picture (1..8)
    int screen_filter;           // Video > Colour > Screen filter: FILTER_*
    int screen_filter_strength;  // ... percent, 0..100 (3D glasses: the depth)
    int screen_filter_size;      // ... the handhelds' and pixels' blocks, pixels of a 1080-line picture (2..24)
    int screen_filter_curve;     // ... the televisions' curved glass, percent (0: flat)
    int screen_filter_hud;       // ... the HUD and menus too: 0 the televisions only, 1 on, 2 off
    // Options > Accessibility > Colour vision (runtime/colour_vision.h): a correction of the presented picture
    int colour_vision;           // COLOUR_VISION_*: 0 off, 1 protanopia, 2 deuteranopia, 3 tritanopia
    int colour_vision_strength;  // percent, 10..100 (COLOUR_VISION_STRENGTH_DEFAULT)
    // Options > Accessibility (runtime/assists.c): assists, each off by default
    bool no_weapon_wear;    // weapons, bows and shields lose no durability and never break
    int weapon_wear;         // how fast they wear out otherwise, percent of the game's (WEAPON_WEAR_MIN..MAX)
    bool infinite_arrows;    // shooting a bow takes no arrows from the pouch
    bool infinite_stamina;   // the stamina wheel never goes down
    int stamina_drain;       // percent of stamina drained (DAMAGE_CHOICES)
    bool infinite_rupees;    // the wallet is kept at 9999 rupees (runtime/rupees.c)
    int item_multiplier;     // 1, 2, 4 or 8: multiply stackable item pickups (runtime/items.c)
    bool free_sprint;        // sprinting takes no stamina while no enemy is fighting Link (runtime/free_sprint.c)
    bool improved_horse;     // the horse steers at once, keeps its speed through a turn, and doesn't stop dead and rear
                             // when it hits something (runtime/improved_horse.c, runtime/sure_footed.c)
    bool collectibles_map_koroks;   // Korok seeds not found yet on the game's map (runtime/collectibles_map.c)
    bool collectibles_map_shrines;  // shrines not found yet on the game's map (runtime/collectibles_map.c)
    bool collectibles_map_bosses;   // overworld mini-bosses not defeated yet on the game's map (runtime/collectibles_map.c)
    bool collectibles_map_chests;   // treasure chests not opened yet on the game's map (runtime/collectibles_map.c)
    bool map_atlas;          // the exact places of what there is to find on the game's map, done and left (runtime/ui/map_atlas.mm)
    bool map_atlas_all;      // (in the regions whose tower isn't activated too)
    unsigned map_atlas_off;  // (the kinds not shown: a bit for each, by CollectKind)
    bool map_atlas_left;     // (only what is left, not what is done)
    int map_pins;            // light beacons of our own: 0 off, 1 on the map, 2 in the world too (runtime/map_pins.c)
    bool more_stamps;        // up to 99,999 stamps on the map instead of 100 (runtime/map_stamps.c)
    bool show_all_places;    // every shrine, tower, lab and stable on the map (runtime/place_display.c)
    bool map_clear_rate;     // the map's completion percentage before the game is cleared (runtime/assists.c)
    bool skip_travel_anim;  // fast travel without its two cutscenes (event_flow.c)
    bool no_enemy_regen;    // Master Mode's enemies do not heal over time (assists.c rt_no_enemy_regen)
    bool cook_great_success;  // every dish cooked at a pot is a great success (assists.c rt_cook_great_success)
    int weather;             // WEATHER_COUNT: the game's, rain or thunderstorms kept out, or one weather held (weather.c)
    bool god_mode;           // Link takes no damage
    bool health_regen;       // Link's hearts slowly refill over time after taking damage (rupees.c rt_hearts_tick)
    bool show_health;        // show Link's numeric health on screen in play (menu.mm, rupees.c)
    bool enemy_hp_numbers;   // show the HP numbers the Champion's Tunic adds without wearing it (assists.c)
    bool sensor_plus_early;  // enable Sensor+ features once the basic sensor is acquired
    bool korok_sensor;       // offer undiscovered Koroks as a Sheikah Sensor target
    bool no_fall_damage;     // Link takes no fall damage (assists.c)
    int game_speed;          // gameplay speed percent (50..200, 100 = normal)
    bool one_hit_kill;       // whatever else takes damage loses all its life at once
    bool silent_link;        // Link's noise channel 1 (whistling and the sounds like it) stays at zero (silent_link.c)
    bool hero_soul_wind;     // Revali's Gale works in shrines and the Trial of the Sword (assists.c rt_hero_soul)
    bool hero_soul_electric; // Urbosa's Fury, likewise
    bool hero_soul_fire;     // Daruk's Protection, likewise
    bool hero_soul_water;    // Mipha's Grace, likewise
    bool rune_no_cd;         // Sheikah Slate runes can be used again at once (assists.c rt_rune_no_cd)
    bool blss;               // Bow Lift Smuggle Slide works as before the game's version 1.8.0 (assists.c rt_blss)
    bool champion_no_cd;     // the four champion abilities recharge at once (champion_staged_recharge.c)
    bool no_bullet_time;     // drawing the bow in the air does not slow time down (link_perks.c)
    bool skip_cutscenes;     // skippable cutscenes are skipped without pressing anything (link_perks.c)
    bool no_rain_slip;       // Link does not slip on wet walls (link_perks.c)
    bool enemies_chase_far;   // enemies follow Link far out of their territory (link_perks.c)
    bool cycle_on_water;     // the Master Cycle Zero floats and drives on water (runtime/cycle_water.c)
    bool horse_call_anywhere; // the called horse comes from any distance, with any saddle (link_perks.c)
    int cryonis_blocks;      // Cryonis blocks that can stand at once (CRYONIS_CHOICES, link_perks.c)
    int climb_speed;         // percent of the speed Link climbs at (MOVE_SPEED_CHOICES, link_perks.c)
    int swim_speed;          // percent of the speed Link swims at (MOVE_SPEED_CHOICES, link_perks.c)
    int run_speed;           // percent of the speed Link walks and runs at (MOVE_SPEED_CHOICES, link_perks.c)
    int sprint_speed;        // the same while he sprints, on top of run_speed (free_sprint.c rt_sprinting)
    bool resist_heat;        // hot places do Link no harm (link_perks.c rt_armor_resist)
    bool resist_cold;        // cold places do Link no harm (link_perks.c rt_armor_resist)
    bool resist_fire;        // Link does not catch fire (link_perks.c rt_armor_resist)
    bool resist_ice;         // Link does not freeze (link_perks.c rt_armor_resist)
    bool resist_shock;       // electricity and lightning do Link no harm (link_perks.c rt_armor_resist)
    int damage_taken;        // percent of the damage Link takes (DAMAGE_CHOICES)
    int damage_dealt;        // percent of the damage everything else takes (DAMAGE_CHOICES)
    int perfect_dodge_window;  // percent of the game's JustAvoidTime (Accessibility > Perfect dodge window)
    int perfect_guard_window;  // percent of the game's 4-frame guard-just window (Accessibility > Perfect guard window)
    bool mirrored_world;     // mirrors the entire world with the player's controls being reversed.
    bool toggle_zl;          // press ZL once in play to hold shield / focus; press again to release (hle/input.c)
    int guard_crouch, guard_scope;  // GUARD_ACTION_* modes for Crouch and Scope
    bool toggle_zr;          // press ZR once in play to draw / hold bow; press again to release (hle/input.c)
    bool toggle_sprint;      // a sprint press while moving keeps sprinting until Link stops (hle/input.c, #1102)
    int menu_text_size;      // overlay text scale, percent (80..150, ui/menu.mm)
    bool old_ui;  // the game's own Options screen with Savage Wind's pages in it, instead of the Savage Wind menu (as SAVAGEWIND_GAME_OPTIONS_SCREEN=1)
    bool menu_remember_pos;  // remember last focused option and scroll position when reopening the F1 overlay
    int text_language;   // index in g_text_languages (runtime/language.h), 0: the host's
    int voice_language;  // index in g_voice_languages, 0: the text language's voices
    bool save_backups;   // Saves > Back up at each start: a copy of the save folder as the game starts (runtime/save_backup.c)
    bool retain_manual_saves;  // Save History: archive manual saves as they are written
    bool native_save_history;  // Save History: include archived checkpoints in the game's Load screen
    char save_dir[512];  // custom save folder path ("": default "save" in data root)
    char game_files_dir[512];  // Savage Wind's folder for the game files in a place the player chose ("": extracted/ in the data root; runtime/paths.h)
    char wrapper_cmd[256];  // optional command to wrap the launched game process ("" = none; %command% or appended)
    bool auto_continue;  // Gameplay > Start at Continue: past the start screen into the latest save (hle/input.c)
    int loading_time;         // Gameplay > Minimum loading screen time: at least this many seconds, 0 off (runtime/loading_hold.c)
    bool game_over_continue;  // Gameplay > Continue after Game Over: the menu's Continue by itself (runtime/game_over.c)
    bool more_armor;     // Gameplay > Up to 160 armors: changed with the game closed only (runtime/more_armor.h)
    int text_speed;      // TEXT_SPEED_*: dialogue text appearance speed (Normal, Fast, Instant)
    int text_size;       // Accessibility > Dialogue text size, percent (TEXT_SIZE_CHOICES, vulkan/exec.c)
    unsigned different_files;  // the videos and songs with other contents the setup told the player about (a CRC-32 of their list), 0: none
    bool menu_tip_seen;  // the start screen's one-time "how to open the menu" note was shown (first PLAY ever)
    bool camera_keep_stealth;  // Gameplay > Keep crouch after camera (runtime/camera_stealth.c)
    int auto_level;      // the level Automatic quality chose last (auto_quality.h AQ_*), -1: none, or a preset was picked since
    uint32_t by_hand;    // the preset's settings the player changed one by one (auto_quality_plan.h AQF_*, a bit each)
} Settings;

#define RUMBLE_STRENGTH_MIN 10
#define RUMBLE_STRENGTH_MAX 100
#define RUMBLE_STRENGTH_DEFAULT 100
// Controls > DualSense speaker (runtime/hle/dualsense_speaker.c): Off by default; Layered keeps main speakers fuller,
// Focused ducks handheld cues further on main speakers.
enum { DS_SPEAKER_OFF = 0, DS_SPEAKER_LAYERED = 1, DS_SPEAKER_FOCUSED = 2, DS_SPEAKER_COUNT };
#define DS_SPEAKER_VOL_MIN 10
#define DS_SPEAKER_VOL_MAX 100
#define DS_SPEAKER_VOL_DEFAULT 50
#define DS_SPEAKER_MAIN_MODE (-1)     // (dualsense_speaker_main not moved: the two below)
#define DS_SPEAKER_MAIN_LAYERED 50
#define DS_SPEAKER_MAIN_FOCUSED 25    // (the Sheikah Sensor: 12, dualsense_speaker.h)
#define STICK_CAM_MIN 100      // (Controller camera speed, percent, in steps of 25; 200 to start with)
#define STICK_CAM_MAX 600
#define STICK_CAM_DEFAULT 200
#define STICK_DEADZONE_DEFAULT 0.10f  // (the Switch's own input service has one: the game expects 0 at rest)
#define HAZE_CHOICES {75, 90, 100, 125, 150}  // (percent of the game's haze: below 75 the whole picture turns teal)
#define HAZE_MIN 75
#define HAZE_MAX 150
#define WIND_STRENGTH_MIN 10
#define WIND_STRENGTH_MAX 400
enum { GRASS_DIST_FOLLOW = 0, GRASS_DIST_POTATO, GRASS_DIST_ORIGINAL, GRASS_DIST_MEDIUM, GRASS_DIST_HIGH, GRASS_DIST_COUNT };
enum { DRAWDIST_ORIGINAL, DRAWDIST_MEDIUM, DRAWDIST_HIGH, DRAWDIST_POTATO, DRAWDIST_COUNT };  // (Original: the game's own
                                                                                  // distances; Potato: nearer)
float draw_distance_factor(void);  // the setting's factor on the game's distances (1: Original)
// Video > Graphics preset: the Advanced options' draw distance, shadows, bloom, depth of field, dynamic resolution,
// anisotropic filtering, anti-aliasing, the game's FXAA, upscaler, asynchronous shaders and render scale at once
// (settings.c k_gpreset). Potato: for weak PCs, the effects off; Original: as on the console (the defaults); High;
// Savage. Console RT, High RT, Savage RT: Original, High and Savage with ray tracing, offered only on a graphics card
// that has it (nvn/vulkan/raytrace.h rtr_supported). PC Handheld: only on one (settings_handheld), taken by itself the
// first time the game starts there.
enum { GPRESET_POTATO, GPRESET_ORIGINAL, GPRESET_HIGH, GPRESET_SAVAGE, GPRESET_CONSOLE_RT, GPRESET_HIGH_RT,
       GPRESET_SAVAGE_RT, GPRESET_HANDHELD, GPRESET_COUNT };
extern const char *const g_gpreset_names[GPRESET_COUNT];
int graphics_preset_current(void);  // the offered preset the settings match, or -1 (Custom)
void graphics_preset_apply(int preset);
// a preset with ray tracing (in game only those of the kind the game started with can be picked: #1363)
static inline bool graphics_preset_rt(int preset) { return preset >= GPRESET_CONSOLE_RT && preset <= GPRESET_SAVAGE_RT; }
// kind: -1 every offered preset; 0 only those without ray tracing, 1 only those with it (in game the list holds the
// kind the game started with: picking one of the other kind changed nothing until a later start, #1363)
int graphics_preset_count(int kind);         // how many presets this machine offers: the rows of Graphics preset
int graphics_preset_id(int row, int kind);   // the preset of an offered row (-1 past the last: Custom)
int graphics_preset_row(int preset, int kind);  // an offered preset's row, or -1
// Automatic quality (Video > Automatic (benchmark)): a level (auto_quality.h AQ_*) applied over the settings. What the
// player set by hand stays, and so does the upscaler when it is another than FSR 1; with all, only the upscaler does.
// Masks of auto_quality_plan.h AQF_*.
extern const char *const g_auto_quality_names[5];    // the levels (ui/auto_quality_ui.mm)
extern const char *const g_auto_quality_titles[17];  // the settings, as their rows in Video are called
int auto_quality_level(void);  // the level the settings come from, the player's own changes aside
int auto_quality_shown(void);  // the level Automatic chose, while the settings are still exactly it (-1: no)
uint32_t auto_quality_apply(int level, bool all, uint32_t *kept);  // what it changed; kept: what it left to the player
uint32_t auto_quality_same(bool all);  // levels that would leave the settings as the next one up does (1 << level)
uint32_t auto_quality_undo(void);  // the last one put back, but for what the player has set since; what it changed
// This machine is a PC handheld (runtime/handheld.h), a Steam Deck; the size of its screen (false: the desktop's)
bool settings_handheld(void);
bool settings_steam_deck(void);
bool settings_handheld_size(int *w, int *h);
const char *settings_file(void);  // savagewind.ini, or SAVAGEWIND_SETTINGS
#define FG_BASE_FPS_CHOICES {0, 30, 40, 45, 60, 72, 90, 120}
#define WEAPON_WEAR_MIN 0    // (Accessibility > Weapon wear, percent: 0 = never wear out, as no_weapon_wear)
#define WEAPON_WEAR_MAX 300
#define WEATHER_COUNT 12  // (weather: 0 the game's, 1 no rain, 2 no thunderstorms, 3 + the game's weather type, held)
extern const char *const g_weather_keys[WEATHER_COUNT];  // (the ini and `weather` names: game, no_rain, ..., sun_shower)
#define CRYONIS_CHOICES {3, 5, 10, 20}  // (blocks at once; 3: the game's own)
#define CRYONIS_MAX 20
#define MOVE_SPEED_CHOICES {50, 75, 100, 125, 150, 200, 300}  // (percent of the game's: run_speed, sprint_speed, climb_speed, swim_speed)
#define DAMAGE_CHOICES {25, 50, 75, 100, 150, 200, 300, 400}  // (Accessibility's damage multipliers, percent)
// (percent; 0: no perfect dodges, so no Flurry Rush; 100: the game's own, 500: 5 times it)
#define PERFECT_DODGE_WINDOW_CHOICES {0, 100, 125, 150, 200, 300, 500}
#define PERFECT_GUARD_WINDOW_CHOICES {100, 150, 200, 300, 500, 1000, 2000, 3000}  // (percent; 3000: about 2 s at 60 fps)
#define PERFECT_DODGE_WINDOW_MAX 500
#define PERFECT_GUARD_WINDOW_MAX 3000  // (the highest the setting goes; the window itself is capped at 2 seconds)
#define TEXT_SIZE_CHOICES {85, 100, 115, 130, 150}            // (Accessibility > Dialogue text size, percent)
#define TEXT_SIZE_DEFAULT_INDEX 1
#define COLOUR_VISION_COUNT 4  // (Accessibility > Colour vision: off, protanopia, deuteranopia, tritanopia)
// Video > Colour > Screen filter (vulkan/screen_filter.h has their shader, exec.c runs it). Televisions, then handhelds
// and pixels (drawn from blocks), then the 3D glasses. Keys: settings.c g_filter_keys.
enum { FILTER_OFF, FILTER_CRT, FILTER_SCANLINES, FILTER_COMPOSITE, FILTER_TAPE, FILTER_MONO, FILTER_LCD, FILTER_DOTS,
       FILTER_GREENS, FILTER_GREYS, FILTER_EARLY, FILTER_MOSAIC, FILTER_FEWER, FILTER_SMOOTH, FILTER_GLASSES, FILTER_COUNT };
static inline bool filter_is_tv(int f) { return f >= FILTER_CRT && f <= FILTER_MONO; }
#define OUTLINE_COLOURS 9  // off, red, orange, yellow, green, cyan, blue, pink, white
static inline bool filter_takes_hud(int f, int hud) { return hud == 1 || (hud == 0 && filter_is_tv(f)); }
static inline bool filter_is_blocks(int f) { return f >= FILTER_LCD && f <= FILTER_SMOOTH; }
extern const char *const g_filter_keys[FILTER_COUNT];
extern const char *const g_colour_vision_keys[COLOUR_VISION_COUNT];  // (the ini's names: off, protanopia, ...)
#define COLOUR_VISION_STRENGTH_DEFAULT 100  // (percent)
#define FOV_CHOICES {70, 80, 90, 100, 110, 120, 130, 140, 150}  // (percent; 100: the game's own)
#define HUD_SIZE_CHOICES {0, 50, 55, 60, 65, 70, 75, 80, 85, 90, 95, 100, 105, 110, 115, 120, 125, 130, 135, 140, 145, 150}  // (percent; 0: hidden, 100: the game's own)
#define MENU_SPEED_CHOICES {70, 80, 90, 100, 125, 150, 175, 200, 250, 300}  // (percent; 100: the game's own)
#define MOUSE_SENS_DEFAULT 3.0f  // (300% of the first default, 1; user, 2026-10-19)
#define MOUSE_SENS_Y_CHOICES {50, 60, 70, 80, 90, 100, 110, 125, 150, 175, 200}  // (percent of the horizontal)
enum { MOTION_INVERT_UD = 1, MOTION_INVERT_LR = 2 };
#define MOTION_SENS_Y_CHOICES {50, 60, 70, 80, 90, 100, 110, 125, 150, 175, 200}  // (percent of the horizontal)
// Where the motion comes from (runtime/hle/motion.c): Automatic tries the controller in use, the same controller seen
// twice (Steam Input, DS4Windows), the handheld's own sensors, then a DSU server; Controller only its own sensors; DSU
// only a DSU server; Off no sensors (the sticks, keys and mouse still tilt a shrine apparatus)
enum { MOTION_SOURCE_AUTO, MOTION_SOURCE_CONTROLLER, MOTION_SOURCE_DSU, MOTION_SOURCE_OFF, MOTION_SOURCE_COUNT };
extern const char *const g_motion_source_keys[MOTION_SOURCE_COUNT];  // (the ini's names: auto, controller, dsu, off)
// Controls > Input source (runtime/hle/input.c): Automatic takes every device, Keyboard/Mouse ignores controllers,
// Controller ignores keyboard and mouse and lets the pointer go, Controller and mouse ignores the keyboard only (what
// "Disable keyboard in play" did until 0.7.3). The F1 menu takes every device always.
enum { INPUT_SOURCE_AUTO, INPUT_SOURCE_KBM, INPUT_SOURCE_CONTROLLER, INPUT_SOURCE_PAD_MOUSE, INPUT_SOURCE_COUNT };
extern const char *const g_input_source_keys[INPUT_SOURCE_COUNT];  // (the ini's names: auto, kbm, controller, controller_mouse)
enum { ICONS_AUTO, ICONS_KEYBOARD, ICONS_XBOX, ICONS_PLAYSTATION, ICONS_NINTENDO, ICONS_STEAMDECK, ICONS_COUNT };
enum {
    BUTTON_LAYOUT_AUTO,
    BUTTON_LAYOUT_NINTENDO,
    BUTTON_LAYOUT_SWAP_AB,
    BUTTON_LAYOUT_XBOX,
    BUTTON_LAYOUT_SWAP_XY,
    BUTTON_LAYOUT_GAMECUBE,
    BUTTON_LAYOUT_COUNT
};

enum { GUARD_ACTION_ON, GUARD_ACTION_OFF, GUARD_ACTION_HOLD, GUARD_ACTION_COUNT };
enum { RSTICK_ROT_0, RSTICK_ROT_90, RSTICK_ROT_180, RSTICK_ROT_270, RSTICK_ROT_COUNT };
enum { ACH_POPUP_CLASSIC, ACH_POPUP_STEAM, ACH_POPUP_PLAYSTATION, ACH_POPUP_XBOX, ACH_POPUP_NONE, ACH_POPUP_COUNT };
extern const char *const g_ach_popup_keys[ACH_POPUP_COUNT];

extern Settings g_settings;

static inline bool settings_kbm_allowed(void) { return g_settings.input_source != INPUT_SOURCE_CONTROLLER; }
static inline bool settings_pad_allowed(void) { return g_settings.input_source != INPUT_SOURCE_KBM; }
static inline bool settings_quick_replace(void) {
    return g_settings.quick_replace_chests || g_settings.quick_replace_ground;
}
static inline bool settings_collectibles_map(void) {
    return g_settings.collectibles_map_koroks || g_settings.collectibles_map_shrines ||
           g_settings.collectibles_map_bosses || g_settings.collectibles_map_chests || g_settings.map_atlas;
}

void settings_load(void);
unsigned settings_weather_forecast_options(void);
unsigned settings_take_weather_refresh(void);  // returns the previous options and consumes the refresh request
void settings_set_weather_forecast_option(int *setting, int value);
void settings_save(void);
void settings_game(bool on);       // the game runs (main.c): saves keep the file's dlss_preset and more_armor
void settings_save_hold(bool on);  // on: g_settings has a benchmark's own values; a save asked for waits for off
int hdr_look_current(void);   // 0 Off, 1..3 the selected slot while its values still match, or 4 (Custom)
void hdr_look_apply(int slot);  // 0 Off, 1..3 a saved slot, into the HDR settings
void hdr_look_store(int slot);  // the HDR settings into slot 1..3
void hdr_look_init_peak(void);  // fill a default slot's unset peak/game/UI from the current display setup
bool settings_save_to(const char *path);  // (savagewind settings: the values as they would be saved, elsewhere)
void settings_reload(void);                // reads savagewind.ini again (savagewind settings set)
// Frame rate > Match display: fps_limit becomes the highest offered rate the display (hz) can show, at least 30 (a
// 280 Hz display: 240; a 60 Hz one: 60). Nothing with another rate chosen or hz unknown (runtime/window_size.c).
void settings_fps_for_display(float hz);
