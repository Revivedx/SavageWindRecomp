// Synthetic presentation checks; no game files or graphics device required. make test-output-scale
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "../runtime/nvn/output_scale.c"
Settings g_settings = {.wide_view = true, .fov = 100, .render_scale = RSCALE_100};
volatile int g_movie_playing;
static bool title, loading, map, pause, in_event, in_dialogue;
bool framepace_menu_ui(void) { return pause; }
bool framepace_map_ui(void) { return map; }
bool framepace_quick_ui(void) { return false; }
bool menu_is_open(void) { return false; }
bool framepace_paused(void) { return pause; }
bool framepace_title_ui(void) { return title; }
bool framepace_loading_ui(void) { return loading; }
bool framepace_loading_black(void) { return loading; }
static bool black;
bool framepace_black_up(void) { return black; }
bool framepace_in_event(void) { return in_event; }
bool framepace_dialogue_ui(void) { return in_dialogue; }
static bool scope_up;
bool ui_scope_frame_up(void) { return scope_up; }
static bool camera_up;
bool rt_camera_rune_active(void) { return camera_up; }
bool fsr3_available(void) { return false; }
bool fsr4_available(void) { return false; }
static bool dlss_on;  // (the Render scale cases below)
bool vk_dlss_available(void) { return dlss_on; }
bool xess_available(void) { return false; }
bool xess_usable(void) { return false; }
bool vk_dlssg_available(void) { return false; }
bool vk_hdr_output(void) { return false; }  // (SDR swapchain: frame_gen_hdr_sdr is false)
int vk_dlssg_max_mult(void) { return 2; }
uint64_t plat_now_ns(void) { return 1000000000; }
static uint64_t presented;
uint64_t renderer_present_count(void) { return presented; }
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}
static uint64_t shown;
uint64_t framepace_shown_frame(void) { return shown; }
float winsize_refresh_rate(void) { return 60; }
WinSize winsize_effective(bool fullscreen) { (void)fullscreen; return (WinSize){1920, 1080}; }
// A hold's worth of frames at one rate: the Dynamic mode's factor after it (tests/test_dynamic_res.c: its decisions)
static double dynamic_after(float fps) {
    for (int i = 0; i < DYN_RES_HOLD || i < fps * DYN_RES_WINDOW; i++) dynamic_res_tick(fps, 0, false);
    return dynamic_factor();
}
static double size_now, size_other;  // (the sizes an upscaler has ready, as shares of the output's)
static bool two_sizes(double ratio) {
    return fabs(size_now * ratio - size_now) < .002 || fabs(size_now * ratio - size_other) < .002;
}
static void near(double actual, double expected) {
    assert(fabs(actual - expected) < 1e-6);
}

int main(void) {
    OutScale o;
    output_scale(2560, 1080, true, &o);  // (before the start screen first comes up, #805)
    near(o.shape, 1); near(o.vx, 320);
    output_scale(1280, 800, true, &o);
    near(o.shape, .9);
    near(o.vw, 1280); near(o.vh, 800);
    near(o.vx, 0); near(o.vy, 0);
    near(1920 * o.sx, 1280); near(1080 * o.sy, 800);

    pause = true;
    g_settings.hud_edges = true;
#ifndef SW_METAL
    assert(fabsf(output_pause_extra_y() - 40) < .001f);
    assert(fabsf(output_ui_extra_y() - 40) < .001f);
    g_settings.hud_edges = false;  // (the pause pages fill a taller window as the map does, without HUD at edges too, #1551)
    assert(fabsf(output_pause_extra_y() - 40) < .001f);
    g_settings.hud_edges = true;
    map = true;
    near(output_pause_extra_y(), 0);
    map = false;
#endif
    pause = false;
#ifndef SW_METAL
    presented = 3;  // (a page's last frames are drawn after the menu is gone)
    assert(fabsf(output_pause_extra_y() - 40) < .001f);
#endif
    presented = 4;
    near(output_pause_extra_y(), 0);
    output_scale(1280, 800, false, &o);
    near(o.shape, 1); near(o.vh, 720); near(o.vy, 40);
    title = true;
    output_scale(1280, 800, true, &o);
#ifdef SW_METAL
    near(o.shape, 1); near(o.vh, 720); near(o.vy, 40);
#else
    near(o.shape, .9); near(o.vh, 800); near(o.vy, 0);
#endif
    output_scale(2560, 1080, true, &o);
#ifdef SW_METAL
    near(o.shape, 1); near(o.vw, 1920); near(o.vx, 320);
#else
    assert(o.shape > 1.3); near(o.vw, 2560); near(o.vx, 0);
#endif
    title = false; loading = true;
    output_scale(1280, 800, true, &o);
    near(o.shape, .9); near(o.vh, 800); near(o.vy, 0);
    near(1920 * o.sx, 1280); near(1080 * o.sy, 800);
    output_scale(1280, 800, false, &o);
    near(o.shape, 1); near(o.vh, 720);
    output_scale(2560, 1080, true, &o);
    near(o.shape, 1); near(o.vw, 1920); near(o.vx, 320);
    // Its band goes on to the window's sides (D1954), with the picture's own pixels where they were
    black = true;
    output_scale_loading_sides(2560, &o);
    near(o.vx, 0); near(o.vw, 2560); near(o.vy, 0); near(o.vh, 1080); near(o.crop[1], 0); near(o.crop[3], 1);
    near((320 - o.vx) / o.vw * o.crop[2] + o.crop[0], 0); near((2240 - o.vx) / o.vw * o.crop[2] + o.crop[0], 1);
    output_scale(2560, 1080, true, &o);  // (the world's last frame, already the window's shape, fills it)
    output_scale_fit_source(2560, 1080, 2560, 1080, &o);
    output_scale_loading_sides(2560, &o);
    near(o.vx, 0); near(o.crop[0], 0); near(o.crop[2], 1);
    output_scale(1920, 1080, true, &o);
    output_scale_loading_sides(1920, &o);
    near(o.vw, 1920); near(o.crop[0], 0); near(o.crop[2], 1);
    g_settings.wide_view = false;  // (Fill wide screens off: bars, as everywhere)
    output_scale(2560, 1080, false, &o);
    output_scale_loading_sides(2560, &o);
    near(o.vx, 320); near(o.crop[2], 1);
    g_settings.wide_view = true;
    loading = false;
    black = false;
    output_scale_loading_sides(2560, &o);
    near(o.vx, 320); near(o.crop[2], 1);
    output_scale(1920, 1200, true, &o);
    near(o.shape, .9); near(o.vh, 1200);

    // A full-height map reveals more terrain within the original pixel scale.
    map = true;
    output_scale(1280, 800, true, &o);
#ifdef SW_METAL
    near(o.shape, .9); near(o.vh, 720); near(o.vy, 40);
    near(output_map_extra_y(), 0);
    output_scale(1024, 768, true, &o);
    near(o.vh, 576); near(o.vy, 96); near(output_map_extra_y(), 0);
#else
    near(o.shape, .9); near(o.vw, 1280); near(o.vh, 800); near(o.vy, 0);
    near(o.crop[1], 0); near(o.crop[3], 1);
    near(output_map_extra_y(), 40);
    near(1920 * o.sx, 1280); near(1080 * o.sy, 800);
    output_scale(1024, 768, true, &o);
    near(o.vh, 768); near(o.vy, 0); near(o.crop[3], 1);
    near(output_map_extra_y(), 120);
#endif
    output_scale(1280, 1024, true, &o);
    near(o.vh, 720); near(o.vy, 152);
    near(output_map_extra_y(), 0);

    output_scale(1280, 800, false, &o);
    near(o.vh, 720); near(o.crop[3], 1); near(output_map_extra_y(), 0);
    output_scale(1920, 1080, true, &o);
    near(o.vh, 1080); near(o.crop[3], 1);
    output_scale(2560, 1080, true, &o);
    near(o.vw, 2560); near(o.crop[2], 1); near(o.crop[3], 1);
    map = false;
    output_scale(1280, 800, true, &o);
    near(o.vh, 800); near(o.crop[3], 1);
#ifndef SW_METAL
    // The taller map stays one presented frame after it closes: its last frame is drawn after the game's screen state has
    // gone back to the minimap (#1551).
    presented = 100;
    map = true;
    assert(output_tall_map(.9f));
    map = false;
    assert(output_tall_map(.9f));
    presented = 101;
    assert(output_tall_map(.9f));
    presented = 102;
    assert(!output_tall_map(.9f));
    assert(!output_tall_map(1));
    presented = 103, map = true;
    assert(output_tall_map(.9f));
    map = false, pause = true;  // (the album, from the map: its own layout at once)
    assert(!output_tall_map(.9f) && output_pause_extra_y() > 0);
    pause = false, presented = 107;  // (past both holds)
    output_scale(1280, 800, true, &o);
    near(output_map_extra_y(), 0);
#endif

    // The world camera's widened values are written back, and what the game sets between two of them starts from its own:
    // also with only the angle or only the aspect set yet, by another thread (#1551: the NPCs' markers jumped).
    {
        static _Alignas(8) unsigned char proj[0x100], copy[0x100];
        float game_t = tanf(.4363323f), game_a = 16.0f / 9.0f, nf[2] = {.1f, 25000}, *pt = (float *)(proj + 0xac), *pa = (float *)(proj + 0xb0);
        memcpy(proj + 0x98, nf, 8), memcpy(copy + 0x98, nf, 8);
        output_scale(1280, 800, true, &o);
        for (int half = 0; half < 4; half++) {  // (bit 0: the game has set the angle, bit 1: the aspect)
            *pt = game_t, *pa = game_a;
            for (int pass = 0; pass < 3; pass++) {
                uint32_t t, a;
                memcpy(&t, pt, 4), memcpy(&a, pa, 4);
                rt_persp((uint64_t)(uintptr_t)proj, &t, &a);
                float ft, fa;
                memcpy(&ft, &t, 4), memcpy(&fa, &a, 4);
                assert(fabsf(ft - game_t / .9f) < 1e-5f && fabsf(fa - 1.6f) < 1e-5f);
                if (half & 1) *pt = game_t;
                if (half & 2) *pa = game_a;
            }
        }
        // (a copy of the widened projection, its tan made again from the angle: already wide, left alone)
        float *ct = (float *)(copy + 0xac), *ca = (float *)(copy + 0xb0), fovy;
        uint32_t t, a;
        *ct = game_t * 1.1f, *ca = game_a;
        memcpy(&t, ct, 4), memcpy(&a, ca, 4);
        rt_persp((uint64_t)(uintptr_t)copy, &t, &a);
        memcpy(&fovy, proj + 0xa0, 4);
        *ct = tanf(fovy / 2);  // (its aspect still as written back)
        memcpy(&t, ct, 4), memcpy(&a, ca, 4);
        rt_persp((uint64_t)(uintptr_t)copy, &t, &a);
        float ft, fa;
        memcpy(&ft, &t, 4), memcpy(&fa, &a, 4);
        assert(fabsf(ft - game_t / .9f) < 1e-5f && fabsf(fa - 1.6f) < 1e-5f);
    }

    // 32:9: the views the game makes from the camera with half its widened aspect are 16:9 there. They stay as made and
    // the world's camera stays the known one; once gone, a camera at the same address is widened again (#1244).
    {
        static _Alignas(8) unsigned char cam[0x100], own[0x100];
        float nf[2] = {.1f, 25000}, cam_t = tanf(.4363323f), own_t = tanf(.8378f), game_a = 16.0f / 9.0f, ft, fa, w[4];
        uint32_t t, a;
        WorldProj wp;
        memcpy(cam + 0x98, nf, 8), memcpy(own + 0x98, nf, 8);
        memcpy(cam + 0xac, &cam_t, 4), memcpy(cam + 0xb0, &game_a, 4);
        output_scale(5120, 1440, true, &o);
        memcpy(&t, cam + 0xac, 4), memcpy(&a, cam + 0xb0, 4);
        rt_persp((uint64_t)(uintptr_t)cam, &t, &a);
        memcpy(&fa, cam + 0xb0, 4);
        near(fa, 32.0 / 9);
        fa /= 2;
        memcpy(own + 0xac, &own_t, 4), memcpy(own + 0xb0, &fa, 4);
        for (int on = 1; on >= 0; on--) {
            rt_persp_own((uint64_t)(uintptr_t)own, on);
            memcpy(&t, own + 0xac, 4), memcpy(&a, own + 0xb0, 4);
            rt_persp((uint64_t)(uintptr_t)own, &t, &a);
            memcpy(&ft, &t, 4), memcpy(&fa, &a, 4);
            near(ft, own_t), near(fa, on ? 16.0 / 9 : 32.0 / 9);
            memcpy(&fa, own + 0xb0, 4);
            near(fa, on ? 16.0 / 9 : 32.0 / 9);
            rt_world_projection(w);
            assert(output_world_proj(&wp));
            near(w[0], on ? cam_t : own_t), near(w[1], 32.0 / 9);
            near(wp.tan_half_fovy, on ? cam_t : own_t);
        }
    }

    // Near-16:9 integer resolutions (1366x768) snap 1:1 instead of rendering 1365px wide (#770).
    for (int wide = 0; wide <= 1; wide++) {
        output_scale(1366, 768, wide != 0, &o);
        near(1920 * o.sx, 1366); near(1080 * o.sy, 768);
        near(1600 * o.scene_sx, 1366); near(900 * o.scene_sy, 768);
        near(o.vw, 1366); near(o.vh, 768); near(o.vx, 0); near(o.vy, 0);
    }

#ifndef SW_METAL
    // Render scale only scales the 3D scene; UI/HUD targets stay at output resolution (#746).
    g_settings.render_scale = RSCALE_75;
    output_scale(1920, 1080, true, &o);
    near(1920 * o.sx, 1920); near(1080 * o.sy, 1080);
    near(1600 * o.scene_sx, 1440); near(900 * o.scene_sy, 810);

    g_settings.render_scale = RSCALE_200;
    output_scale(1920, 1080, true, &o);
    near(1920 * o.sx, 1920); near(1080 * o.sy, 1080);
    near(1600 * o.scene_sx, 3840); near(900 * o.scene_sy, 2160);
    g_settings.render_scale = RSCALE_100;
#endif
    // Pre-rendered 16:9 movies keep their aspect ratio instead of stretching or squishing (#838).
    g_movie_playing = 1;
    output_scale(2560, 1080, true, &o);
    near(o.shape, 1); near(o.vw, 1920); near(o.vh, 1080); near(o.vx, 320); near(o.vy, 0);
    output_scale(1280, 800, true, &o);
    near(o.shape, 1); near(o.vw, 1280); near(o.vh, 720); near(o.vx, 0); near(o.vy, 40);
    g_movie_playing = 0;


    // Dynamic resolution never draws the scene under a third of the window's lines: at 100% down to 3.0x, at 75% to
    // 2.0x (2.4 would be under), at 50% (the Potato preset) to 1.5x, its fixed size before
    near(k_dyn_res_factors[dyn_res_max_step()], 3.0);
    g_settings.render_scale = RSCALE_75;
    near(k_dyn_res_factors[dyn_res_max_step()], 2.0);
    g_settings.render_scale = RSCALE_50;
    near(k_dyn_res_factors[dyn_res_max_step()], 1.5);
    g_settings.render_scale = RSCALE_100;

#ifndef SW_METAL
    // Render scale with a temporal upscaler (DLSS here): up to 100%, in Native (DLAA) 100%. A stored value it doesn't
    // offer runs as 100%; render_scale_fit, from the menus, sets it to 100% and back when it is offered again.
    dlss_on = true;
    g_settings.upscaler = UPSCALE_DLSS, g_settings.upscale_quality = UPQ_QUALITY;
    g_settings.render_scale = RSCALE_75;
    assert(render_scale_offered(RSCALE_75) && render_scale_now() == RSCALE_75);
    g_settings.render_scale = RSCALE_150;
    assert(!render_scale_offered(RSCALE_150) && render_scale_now() == RSCALE_100);
    assert(g_settings.render_scale == RSCALE_150);  // (stored as it was until a menu fits it)
    render_scale_fit();
    assert(g_settings.render_scale == RSCALE_100);
    g_settings.upscaler = UPSCALE_OFF;  // (stepping on to no upscaler: the 150% comes back)
    render_scale_fit();
    assert(g_settings.render_scale == RSCALE_150);
    g_settings.upscaler = UPSCALE_DLSS, g_settings.upscale_quality = UPQ_NATIVE;
    g_settings.render_scale = RSCALE_75;
    assert(!render_scale_offered(RSCALE_75) && render_scale_now() == RSCALE_100);
    render_scale_fit();
    assert(g_settings.render_scale == RSCALE_100);
    g_settings.upscale_quality = UPQ_DYNAMIC;  // (on to Dynamic: 75% is offered again and comes back)
    render_scale_fit();
    assert(g_settings.render_scale == RSCALE_75);
    g_settings.render_scale = RSCALE_50;
    assert(render_scale_offered(RSCALE_50) && render_scale_now() == RSCALE_50);
    g_settings.upscale_quality = UPQ_NATIVE;  // (a value the player set: fitted to 100%, kept once set in its row)
    render_scale_fit();
    render_scale_chosen();
    g_settings.upscale_quality = UPQ_DYNAMIC;
    render_scale_fit();
    assert(g_settings.render_scale == RSCALE_100);
    dlss_on = false, g_settings.upscaler = UPSCALE_OFF, g_settings.upscale_quality = UPQ_QUALITY;
    g_settings.render_scale = RSCALE_100;
#endif
    // Cutscenes at 16:9: non-dialogue events keep 16:9 when enabled; play and dialogues still fill.
    in_event = true; in_dialogue = false; g_settings.cutscenes_16_9 = false;
    output_scale(2560, 1080, true, &o);
    assert(o.shape > 1.3);
    g_settings.cutscenes_16_9 = true;
    output_scale(2560, 1080, true, &o);
    near(o.shape, 1); near(o.vw, 1920); near(o.vx, 320);
    output_scale(1280, 800, true, &o);
    near(o.shape, 1); near(o.vh, 720); near(o.vy, 40);
    in_dialogue = true;
    output_scale(1280, 800, true, &o);
    near(o.shape, .9);
    in_event = false; in_dialogue = false; g_settings.cutscenes_16_9 = false;
    // The scope's frame up (#1189): 16:9 with bars on a taller window, and on a wider one (#1355)
    scope_up = true;
    output_scale(1280, 800, true, &o);
    near(o.shape, 1); near(o.vh, 720); near(o.vy, 40);
    output_scale(2560, 1080, true, &o);
    near(o.shape, 1); near(o.vw, 1920); near(o.vx, 320);
    scope_up = false;
    output_scale(2560, 1080, true, &o);
    assert(o.shape > 1.3);
    output_scale(1280, 800, true, &o);
    near(o.shape, .9);
    // The Camera rune up (#1251, #1355): 16:9 with bars, as its pictures are, on a taller window and a wider one
    camera_up = true;
    output_scale(5120, 1440, true, &o);
    near(o.shape, 1); near(o.vw, 2560); near(o.vx, 1280);
    output_scale(1280, 800, true, &o);
    near(o.shape, 1); near(o.vh, 720); near(o.vy, 40);
    camera_up = false;
    output_scale(5120, 1440, true, &o);
    assert(o.shape > 1.5);

    // The Dynamic mode with an upscaler that has only two sizes ready (FSR 4, #1798): it moves between those two
    {
        Settings before = g_settings;
        dlss_on = true, shown = 1000;
        g_settings.upscaler = UPSCALE_DLSS, g_settings.upscale_quality = UPQ_DYNAMIC, g_settings.fps_limit = 60;
        g_settings.render_scale = RSCALE_100;
        dynamic_res_reset();
        near(dynamic_after(30), 1.3);
        near(dynamic_after(40), 1.0);  // (the first size's gain counts once full size is measured on both sides of it, #589)
        near(dynamic_after(30), 1.3);  // (it did gain)
        near(dynamic_after(40), 1.5);
        size_now = 1 / 1.5, size_other = 1 / 1.3;
        dynamic_res_size_ok = two_sizes;
        near(dynamic_after(46), 1.5);  // (1.7 would be a third size)
        near(dynamic_after(80), 1.3);
        size_now = 1 / 1.3, size_other = 1 / 1.5;
        near(dynamic_after(80), 1.3);  // (and so would 1.0)
        near(dynamic_after(46), 1.5);
        // (two heavy minutes with only those two sizes, 40 fps at 1.3x: it stays at 1.5x where that gains, goes back to
        // 1.3x where it doesn't, and never asks for a third one, not even to measure a size once more, #589)
        for (int gains = 1; gains >= 0; gains--) {
            dynamic_res_size_ok = NULL;
            dynamic_res_reset();
            near(dynamic_after(30), 1.3), near(dynamic_after(40), 1.0), near(dynamic_after(30), 1.3);
            dynamic_res_size_ok = two_sizes;
            for (int i = 0; i < 46 * 120; i++) {
                bool small = dynamic_factor() > 1.4;
                size_now = 1 / (small ? 1.5 : 1.3), size_other = 1 / (small ? 1.3 : 1.5);
                dynamic_res_tick(small && gains ? 46 : 40, 0, false);
                assert(fabs(dynamic_factor() - 1.3) < 1e-6 || fabs(dynamic_factor() - 1.5) < 1e-6);
            }
            near(dynamic_factor(), gains ? 1.5 : 1.3);
        }
        dynamic_res_size_ok = NULL;
        dynamic_res_reset();
        assert(!dynamic_res_loading);
        loading = true;
        dynamic_res_tick(60, 0, false);
        loading = false;
        assert(dynamic_res_loading);
        dlss_on = false, shown = 0;
        g_settings = before;
    }

    // the start screen's logo in every language, and the artwork, which is not it
    assert(output_title_logo(382, 300) && output_title_logo(596, 187));
    assert(!output_title_logo(1280, 720) && !output_title_logo(1920, 1080) && !output_title_logo(480, 720));

    puts("PASS: taller map viewport, 16:9 fallback, disabled fill, title, loading, movies, cutscenes 16:9, ultrawide, "
         "dynamic floor and render scale with DLSS, scope at 16:9, dynamic with two sizes");
}
