#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "../runtime/nvn/hud_scale.h"

#define NEAR(a, b) (fabs((double)(a) - (double)(b)) < 1e-4)

// x and y on screen of a point of a pane, through its view rows and the layer's projection
static void project(const float *v, float m00, float m11, float x, float y, float *nx, float *ny) {
    float vx = v[0] * x + v[1] * y + v[3], vy = v[4] * x + v[5] * y + v[7], vz = v[8] * x + v[9] * y + v[11];
    *nx = m00 * vx / -vz, *ny = m11 * vy / -vz;
}

int main(void) {
    // Pause chrome uses the native outer bands, leaving description borders and inventory rows alone.
    assert(hud_pause_anchor(308, 360) == 1 && hud_pause_anchor(-318, 360) == -1);
    assert(hud_pause_anchor(224, 360) == 0 && hud_pause_anchor(-253, 360) == 0);
    assert(NEAR(hud_pause_edge_dy(.77f, .9f), .1f));
    assert(NEAR(hud_pause_edge_dy(-.8f, .9f), -.1f));
    assert(hud_pause_edge_dy(.9f, 1) == 0 && hud_pause_edge_dy(-.9f, 1.5f) == 0);
    float margin[4] = {100, 100, 100, 100};
    float top[4] = {3900, 100, -2000, 400}, bottom[4] = {3900, 100, -1900, -300};
    float right[4] = {100, 700, 1900, 400}, left[4] = {100, 700, -2000, 300};
    assert(hud_pause_frame_part(margin, 4000, 800, top) == 1);
    assert(hud_pause_frame_part(margin, 4000, 800, bottom) == -1);
    assert(hud_pause_frame_part(margin, 4000, 800, right) == 2);
    assert(hud_pause_frame_part(margin, 4000, 800, left) == 2);
    top[2] += 10;  // arbitrary rectangles and unrelated window margins are rejected
    assert(hud_pause_frame_part(margin, 4000, 800, top) == 0);
    top[2] -= 10; margin[0] = margin[1] = margin[2] = margin[3] = 8;
    assert(hud_pause_frame_part(margin, 4000, 800, top) == 0);

    // The album's and the runes' window, and a picture drawn with that window's size left in its constants (#1551).
    float wt[4] = {1038, 162, -640, 304}, wb[4] = {1038, 162, -398, -142}, wr[4] = {242, 446, 398, 304};
    float wl[4] = {242, 446, -640, 142}, picture[4] = {214, 120, -107, 60}, icon[4] = {240, 1, 0, 0};
    assert(hud_window_piece(1280, 608, wt) && hud_window_piece(1280, 608, wb));
    assert(hud_window_piece(1280, 608, wr) && hud_window_piece(1280, 608, wl));
    assert(!hud_window_piece(1280, 608, picture) && !hud_window_piece(1500, 608, picture));
    assert(!hud_window_piece(1280, 608, icon) && !hud_window_piece(0, 0, picture));

    // Native action-button cluster, its label and shadow all retain the conversation coordinate band.
    for (int i = 0; i < 3; i++) {
        float edge = (float[]){1, .9f, .75f}[i];
        assert(hud_context_keeps(true, 80.0f / 640, -220.0f / 360 * edge, 1, edge));
        assert(hud_context_keeps(true, 190.0f / 640, -216.0f / 360 * edge, 1, edge));
        assert(hud_context_keeps(true, -85.0f / 640, -220.0f / 360 * edge, 1, edge));
        assert(hud_context_keeps(true, 140.0f / 640, -246.0f / 360 * edge, 1, edge));
        // (the strip behind the sensor's "Shrine Nearby" is in the band too: exec.c hud_context_native asks whose pane it is, #1839)
        assert(hud_context_keeps(true, 241.0f / 640, -182.0f / 360 * edge, 1, edge));
        assert(!hud_context_keeps(true, 335.5f / 640, -290.0f / 360 * edge, 1, edge));
        assert(!hud_context_keeps(true, 392.0f / 640, -222.0f / 360 * edge, 1, edge));
        assert(!hud_context_keeps(true, 392.0f / 640, -262.0f / 360 * edge, 1, edge));
        assert(!hud_context_keeps(true, .8f, -.7f * edge, 1, edge));  // clock/minimap
        assert(!hud_context_keeps(true, -.7f, -.7f * edge, 1, edge)); // location name
        assert(!hud_context_keeps(true, .2f, .2f, 1, edge));         // quick selector
    }

    assert(!hud_context_keeps(false, 80.0f / 640, -220.0f / 360, 1, 1));

    // Synthetic Y-flipped glyph matrix with an already-tall aspect of 1.6 at 1280x800.
    float text[16] = {1.5f, 0, 0, 190, 0, -2.4f, 0, -550,
                      0, 0, -1, 998, 0, 0, -1, 1000};
    float correction[2];
    assert(hud_combined_shape(text, 128, .9f, correction));
    assert(correction[0] == 1 && correction[1] == 1);
    float glyph_y = text[7] / text[15];
    hud_edge_matrix(text, -.1f);
    assert(NEAR((text[7] / text[15] - glyph_y) * 400, -40));
    // The title's appearance scales X/Y differently. It still needs the same placement as its shadow.
    text[6] = 0;  // restore the unshifted native input before classifying another draw
    text[0] = 1.4f; text[5] = -2.34f;
    assert(hud_combined_shape(text, 128, .9f, correction));
    assert(correction[0] == 1 && correction[1] == 1);
    assert(!hud_combined_shape(text, 560, .9f, correction));
    text[5] = -text[0] * (16.0f / 9.0f);  // cached console projection after resizing
    assert(hud_combined_shape(text, 128, .9f, correction));
    assert(correction[0] == 1 && correction[1] == .9f);
    assert(hud_combined_shape(text, 128, 1.5f, correction));
    assert(NEAR(correction[0], 1 / 1.5f) && correction[1] == 1);
    text[15] = -1;  // screen-space stamp sprites use a different transform
    assert(!hud_combined_shape(text, 128, .9f, correction));
    // A text block at the layout's very middle (a sign's text, #947): only in a talk window
    float centred[16] = {1.39091f, 0, 0, 0, 0, -2.22546f, 0, 0, 0, 0, -1.0002f, 987.29f, 0, 0, -1, 989.092f};
    assert(!hud_combined_shape(centred, 128, .9f, correction));
    assert(hud_combined_shape_at(centred, 128, .9f, correction, true));
    assert(correction[0] == 1 && correction[1] == 1);
    hud_edge_matrix(centred, -.1f);
    assert(NEAR(centred[7] / centred[15] * 600, -60));

    // The event clears before the final MessageDialog stops drawing.
    bool held = hud_dialogue_holds(false, true, true);
    assert(held);
    held = hud_dialogue_holds(held, false, true);
    assert(held);
    assert(hud_edge_mode(true, .9f, false, false, false, held) == 2);
    assert(hud_edge_moves(2, .8f, .9f));
    assert(!hud_edge_moves(2, -.8f, .9f));
    held = hud_dialogue_holds(held, false, false);
    assert(!held);
    assert(hud_edge_mode(true, .9f, false, false, false, held) == 1);
    assert(!hud_dialogue_holds(false, false, true));  // incidental speech never drew during an event
    assert(!hud_dialogue_holds(true, true, false));  // dialogue closed while another event is still running

    // The zones: the middle third of the screen stays on the centre, the others go to their edge
    assert(hud_anchor(-0.9f, 1) == -1 && hud_anchor(0.9f, 1) == 1 && hud_anchor(0.1f, 1) == 0);
    assert(hud_anchor(-0.3f, 1) == 0 && hud_anchor(-0.34f, 1) == -1);
    assert(hud_anchor(0.5f, 0.75f) == 0.75f);  // (a window wider than 16:9: the HUD's edge is inside the window's)

    // A pane in the top left corner keeps the corner: 50% of the way there, half the size
    float m00 = 1.545f, m11 = 2.747f, v[12] = {1, 0, 0, -600, 0, 1, 0, 300, 0, 0, 1, -1000};
    float x0, y0, x1, y1, a0, b0, a1, b1;
    project(v, m00, m11, 0, 0, &x0, &y0);
    project(v, m00, m11, 100, -50, &x1, &y1);
    hud_scale_view(v, 0.5f, m00, m11, -1, 1);
    project(v, m00, m11, 0, 0, &a0, &b0);
    project(v, m00, m11, 100, -50, &a1, &b1);
    assert(NEAR(a0, -1 + (x0 + 1) * 0.5f) && NEAR(b0, 1 + (y0 - 1) * 0.5f));
    assert(NEAR(a1 - a0, (x1 - x0) * 0.5f) && NEAR(b1 - b0, (y1 - y0) * 0.5f));

    // The same with the view in the matrix (text, the clock): a point, row by row
    float m[16] = {0.002f, 0, 0, 0.8f, 0, -0.003f, 0, -0.8f, 0, 0, 0, 0, 0, 0, -1, 1};
    hud_scale_matrix(m, 0.5f, 1, -1);
    assert(NEAR(m[3] / m[15], 1 + (0.8f - 1) * 0.5f) && NEAR(m[7] / m[15], -1 + (-0.8f + 1) * 0.5f));
    assert(NEAR(m[0], 0.001f) && NEAR(m[5], -0.0015f));

    // The minimap's scissor in pixels goes with its corner: 1920 wide, the right edge stays
    double p = 1700, n = 200;
    hud_scale_span(&p, &n, 960, 960, 0.5f, 0);
    assert(NEAR(n, 100) && NEAR(p, 1810));
    // and in the middle it stays around the centre
    p = 860, n = 200;
    hud_scale_span(&p, &n, 960, 960, 0.5f, 0);
    assert(NEAR(n, 100) && NEAR(p, 910));

    // Bigger than the game's: from the same corner, 1.5 times the size
    p = 1700, n = 200;
    hud_scale_span(&p, &n, 960, 960, 1.5f, 0);
    assert(NEAR(n, 300) && NEAR(p, 1590));
    float big[12] = {1, 0, 0, -600, 0, 1, 0, 300, 0, 0, 1, -1000};
    project(big, m00, m11, 0, 0, &x0, &y0);
    hud_scale_view(big, 1.5f, m00, m11, -1, 1);
    project(big, m00, m11, 0, 0, &a0, &b0);
    assert(NEAR(a0, -1 + (x0 + 1) * 1.5f) && NEAR(b0, 1 + (y0 - 1) * 1.5f));

    // HUD at edges on a 21.5:9 window, 1720x720: the minimap's mask went from the 16:9 band's right edge (1500) to the
    // window's; it shrinks to the window's edge, as the minimap does
    p = 1520, n = 180;
    hud_scale_span(&p, &n, 860, 640, 0.8f, 220);
    assert(NEAR(n, 144) && NEAR(p, 1560));
    // the same down a 4:3 window, 960x720
    p = 560, n = 140;
    hud_scale_span(&p, &n, 360, 270, 0.5f, 90);
    assert(NEAR(n, 70) && NEAR(p, 640));

    // Hidden HUD (0%): collapses spans, view and combined matrices to the corner/center anchor (#780)
    p = 1700, n = 200;
    hud_scale_span(&p, &n, 960, 960, 0.0f, 0);
    assert(NEAR(n, 0) && NEAR(p, 1920));
    float zero[12] = {1, 0, 0, -600, 0, 1, 0, 300, 0, 0, 1, -1000};
    hud_scale_view(zero, 0.0f, m00, m11, -1, 1);
    project(zero, m00, m11, 0, 0, &a0, &b0);
    assert(NEAR(a0, -1) && NEAR(b0, 1));

    // A quick menu's bar keeps its size; the hearts, the minimap and the clock don't
    assert(hud_quick_keeps(0, 0.27f, 1, 1) && hud_quick_keeps(-0.5f, 0.3f, 1, 1) && hud_quick_keeps(0.64f, 0.63f, 1, 1));
    assert(!hud_quick_keeps(-0.85f, 0.85f, 1, 1) && !hud_quick_keeps(0.8f, -0.75f, 1, 1) && !hud_quick_keeps(0.5f, -0.8f, 1, 1));

    // HUD at edges on taller windows (shape < 1)
    assert(NEAR(hud_edge_dy(0.8f, 0.8f, 0.8f), 0.2f));
    assert(NEAR(hud_edge_dy(-0.8f, 0.8f, 0.8f), -0.2f));
    assert(NEAR(hud_edge_dy(0, 0.8f, 0.8f), 0));
    assert(NEAR(hud_edge_dy(0.8f, 0.8f, 1.2f), 0));  // (wide window: no vertical edge shift)

    // Top and bottom pane view matrices shifted to window edges
    float v_top[12] = {1, 0, 0, -600, 0, 1, 0, 300, 0, 0, 1, -1000};
    project(v_top, m00, m11, 0, 0, &x0, &y0);
    hud_edge_view(v_top, m11, 0.2f);
    project(v_top, m00, m11, 0, 0, &a0, &b0);
    assert(NEAR(a0, x0) && NEAR(b0, y0 + 0.2f));

    float v_bot[12] = {1, 0, 0, 600, 0, 1, 0, -300, 0, 0, 1, -1000};
    project(v_bot, m00, m11, 0, 0, &x0, &y0);
    hud_edge_view(v_bot, m11, -0.2f);
    project(v_bot, m00, m11, 0, 0, &a0, &b0);
    assert(NEAR(a0, x0) && NEAR(b0, y0 - 0.2f));

    // Matrix with view in it (clock, text)
    float m_top[16] = {0.002f, 0, 0, 0.8f, 0, -0.003f, 0, 0.6f, 0, 0, 0, 0, 0, 0, -1, 1};
    hud_edge_matrix(m_top, 0.2f);
    assert(NEAR(m_top[7] / m_top[15], 0.8f));

    // Scissor vertical offset on 1080h display with shape 0.8 (shift is 540 * 0.2 = 108)
    assert(NEAR(hud_edge_scissor_dy(900, 1080, 0.8), 108.0));
    assert(NEAR(hud_edge_scissor_dy(180, 1080, 0.8), -108.0));
    assert(NEAR(hud_edge_scissor_dy(540, 1080, 0.8), 0.0));

    // HUD at edges: off in a menu, the title and a load; in an event only its top part moves (#599)
    assert(hud_edge_mode(true, 0.9f, false, false, false, false) == 1);
    assert(hud_edge_mode(true, 0.9f, false, false, false, true) == 2);
    assert(!hud_edge_mode(false, 0.9f, false, false, false, false));
    assert(!hud_edge_mode(true, 1, false, false, false, false));
    assert(!hud_edge_mode(true, 0.9f, true, false, false, false));
    assert(!hud_edge_mode(true, 0.9f, false, true, false, false));
    assert(!hud_edge_mode(true, 0.9f, false, false, true, false));
    assert(hud_edge_moves(1, -0.8f, 0.9f) && hud_edge_moves(1, 0.3f, 0.9f) && !hud_edge_moves(0, 0.8f, 0.9f));
    // in an event: the area name (0.53 of the band) and the hearts go to the edge; a chest's item box (its top piece at
    // 0.36) and a talk box (low down) stay in the band
    assert(hud_edge_moves(2, 0.53f * 0.9f, 0.9f) && hud_edge_moves(2, 0.85f * 0.75f, 0.75f));
    assert(!hud_edge_moves(2, 0.36f * 0.9f, 0.9f) && !hud_edge_moves(2, -0.65f * 0.9f, 0.9f));

    // The quick menus' bar is kept in place with HUD at edges alone too, at HUD size 100 (#696)
    assert(hud_quick_tracked(100, true) && hud_quick_tracked(80, false) && !hud_quick_tracked(100, false));
    // and the quick-select frames at 16:10 (shape 0.9): their top pieces (y about 0.33) are inside the kept bar
    assert(hud_quick_keeps(0, 0.33f, 1, 0.9f) && hud_quick_keeps(0.4f, 0.4f, 1, 0.9f));

    // HUD at edges keeps only the bar (pieces up to ~0.41 of the band), not the area name over it (~0.53), at any shape
    assert(hud_quick_bar(0, 0.37f * 0.9f, 1, 0.9f) && hud_quick_bar(-0.4f, 0.40f * 0.75f, 1, 0.75f));
    assert(!hud_quick_bar(0, 0.53f * 0.9f, 1, 0.9f) && !hud_quick_bar(0, 0.53f * 0.75f, 1, 0.75f));
    assert(hud_quick_keeps(0, 0.53f * 0.9f, 1, 0.9f));  // (HUD size still keeps the name at the game's size)
    // The same for scissors, in pixels: at 1024x768 (shape 0.75) the bar's are kept, the minimap's mask is not
    assert(hud_quick_bar_px(512, 280, 1024, 768, 0.75) && hud_quick_bar_px(330, 300, 1024, 768, 0.75));
    assert(!hud_quick_bar_px(919, 622, 1024, 768, 0.75) && !hud_quick_bar_px(100, 60, 1024, 768, 0.75));
    assert(!hud_quick_bar_px(512, 230, 1024, 768, 0.75) && !hud_quick_bar_px(512, 384, 0, 768, 0.75));

    // HUD at edges on wider windows (shape > 1)
    assert(hud_edge_mode(true, 1.5f, false, false, false, false) == 1);
    assert(hud_edge_mode(true, 1.5f, false, false, false, true) == 2);
    assert(NEAR(hud_edge_dx(0.8f, 0.8f, 1.25f), 0.2f));
    assert(NEAR(hud_edge_dx(-0.8f, 0.8f, 1.25f), -0.2f));
    assert(NEAR(hud_edge_dx(0, 0.8f, 1.25f), 0));
    assert(NEAR(hud_edge_dx(0.8f, 0.8f, 0.8f), 0));

    float v_right[12] = {1, 0, 0, 400, 0, 1, 0, 0, 0, 0, 1, -1000};
    project(v_right, m00, m11, 0, 0, &x0, &y0);
    hud_edge_view_x(v_right, m00, 0.2f);
    project(v_right, m00, m11, 0, 0, &a0, &b0);
    assert(NEAR(a0, x0 + 0.2f) && NEAR(b0, y0));

    float v_left[12] = {1, 0, 0, -400, 0, 1, 0, 0, 0, 0, 1, -1000};
    project(v_left, m00, m11, 0, 0, &x0, &y0);
    hud_edge_view_x(v_left, m00, -0.2f);
    project(v_left, m00, m11, 0, 0, &a0, &b0);
    assert(NEAR(a0, x0 - 0.2f) && NEAR(b0, y0));

    float m_right[16] = {0.002f, 0, 0, 0.6f, 0, -0.003f, 0, 0.5f, 0, 0, 0, 0, 0, 0, -1, 1};
    hud_edge_matrix_x(m_right, 0.2f);
    assert(NEAR(m_right[3] / m_right[15], 0.8f));

    // Scissor horizontal offset on 1280w display with shape 1.25 (edge_x = 0.8, shift is 640 * 0.2 = 128)
    assert(NEAR(hud_edge_scissor_dx(1100, 1280, 1.25), 128.0));
    assert(NEAR(hud_edge_scissor_dx(180, 1280, 1.25), -128.0));
    assert(NEAR(hud_edge_scissor_dx(640, 1280, 1.25), 0.0));
    assert(NEAR(hud_edge_scissor_dx(1100, 1280, 0.8), 0.0));

    // A window's background capture: the source rectangle (c3[22..26]: offset, scale, rotation) narrowed on a wider
    // window (#1093) and shortened on a taller one (#947); 16:9 untouched
    {
        float g[27] = {0};
        g[22] = .1f, g[23] = -.2f, g[24] = .5f, g[25] = .25f;
        assert(!hud_capture_crop(g, 1, 0) && g[24] == .5f && g[25] == .25f);
        assert(hud_capture_crop(g, 4.0f / 3, 0));
        assert(NEAR(g[24], .375f) && NEAR(g[25], .25f) && NEAR(g[22], .1f) && NEAR(g[23], -.2f));
        g[24] = .5f;
        assert(hud_capture_crop(g, .9f, 0));
        assert(NEAR(g[24], .5f) && NEAR(g[25], .225f) && NEAR(g[23], -.2f));
        float whole[27] = {0};  // (the whole picture: left as it is, #1305)
        whole[24] = whole[25] = 1;
        assert(!hud_capture_crop(whole, 2560.0f / 1080 * 9 / 16, 0) && whole[24] == 1 && whole[25] == 1);
        assert(!hud_capture_crop(whole, .9f, 0) && whole[24] == 1 && whole[25] == 1);
    }

    // A location's name fading out on a wider window (#1243)
    assert(hud_text_flat(16.0f / 9, 1) && hud_text_flat(16.0f / 9, 2) && hud_text_flat(1.876f, 2) && hud_text_flat(1.876f, 1.3125f));
    assert(!hud_text_flat(1.876f, 1) && !hud_text_flat(3.556f, 2) && !hud_text_flat(16.0f / 9 * 1.3125f, 1.3125f));

    // Combined matrix layout position recovery for shop text matching (#1126)
    {
        float m11_16_9 = 2.7474774f, m00_16_9 = m11_16_9 / (16.0f / 9.0f), lx, ly;
        float m_tall[16] = {m00_16_9, 0, 0, m00_16_9 * 320.0f, 0, -m11_16_9 * 0.9f, 0, m11_16_9 * 0.9f * 210.0f,
                            0, 0, 0, 0, 0, 0, -1, 1000};
        hud_combined_layout_xy(m_tall, 0.9f, &lx, &ly);
        assert(NEAR(lx, 320.0f) && NEAR(ly, 210.0f));

        float m_wide[16] = {m00_16_9 / 1.3125f, 0, 0, (m00_16_9 / 1.3125f) * -280.0f, 0, -m11_16_9, 0, m11_16_9 * -190.0f,
                            0, 0, 0, 0, 0, 0, -1, 1000};
        hud_combined_layout_xy(m_wide, 1.3125f, &lx, &ly);
        assert(NEAR(lx, -280.0f) && NEAR(ly, -190.0f));
    }

    // The pause pages' chrome on a taller window, every piece with the edge it belongs to (#1551)
    {
        float dy, st, c;
        hud_pause_pane_place(-1, 1, .4f, .75f, .75f, &dy, &st, &c);         // header band at the top
        assert(NEAR(dy, .25f) && st == 1);
        hud_pause_pane_place(.842f, 1, -.75f, -.40f, .75f, &dy, &st, &c);   // corner ornament at the bottom
        assert(NEAR(dy, -.25f) && st == 1);
        hud_pause_pane_place(-1, 1, -.75f, .75f, .75f, &dy, &st, &c);       // a full-height piece stays
        assert(dy == 0 && st == 1);
        hud_pause_pane_place(-1, 1, -.5f, .5f, .75f, &dy, &st, &c);         // screen-wide middle band stretches
        assert(dy == 0 && NEAR(st, 1.5f) && NEAR(c, 0));
        hud_pause_pane_place(-1, 1, -.6f, -.53f, .75f, &dy, &st, &c);       // screen-wide fog strip low down
        assert(NEAR(dy, -.25f));
        hud_pause_pane_place(-.2f, .2f, -.1f, .1f, 1, &dy, &st, &c);        // 16:9: nothing moves
        assert(dy == 0 && st == 1);
    }

    puts("PASS: hud_scale");
}
