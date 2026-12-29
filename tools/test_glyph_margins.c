// The real sheet compositor and upscaler, with a synthetic icon in place of the device/font renderer.
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "input_bind.h"
#include "nvn/text_upscale.h"

#define CELL 50
#include "glyph_redraw.inc"

enum { KEEP, COPY, DRAW };
static int mode, cell_w, cell_h;
static const int no_face[2][FACE_SLOTS];  // (the face buttons: draw_glyph's, below)

static bool draw_glyph(Canvas *c, Box b, int code, int kind, bool pack, int *copy, const int face[2][FACE_SLOTS], int lswap, bool in_game) {
    (void)b; (void)kind; (void)pack; (void)face; (void)lswap; (void)in_game;
    *copy = 0;
    if (code != 0xE091 || mode == KEEP) return false;
    if (mode == COPY) { *copy = 0xE041; return false; }
    c->a[(cell_h * c->k / 2) * c->n + cell_w * c->k / 2] = 1;
    return true;
}

typedef struct { unsigned cases, dirty, outside, interior, guards, rgb; } Result;

static void check_sheet(unsigned k, unsigned target, bool clipped, Result *result) {
    // Every cell is grey, with transparent one-texel gutters. Test every position,
    // including the corners, with padding and with no final right/bottom gutter.
    SheetFont f = {.cols = 3, .rows = 3, .cw = 8, .ch = 6, .pack = true};
    f.sheet_w = f.cols * (f.cw + 1) + (clipped ? 0 : 3);
    f.sheet_h = f.rows * (f.ch + 1) + (clipped ? 0 : 3);
    memset(f.idx, 0xff, sizeof f.idx);
    unsigned from = target ? 0 : 1;
    f.idx[0x91 - 0x40] = target;
    f.idx[1] = from;
    f.idx[0x4a - 0x40] = (target + 1) % 9;  // a kept Home icon
    cell_w = f.cw, cell_h = f.ch;
    unsigned w = f.sheet_w, h = f.sheet_h, W = w * k, H = h * k;
    size_t bytes = (size_t)W * H;
    uint8_t *orig = calloc((size_t)w * h, 1), *base = malloc(bytes), *storage = malloc(bytes + 64);
    uint8_t *rgb_base = malloc((size_t)w * h * 3), *rgb = malloc((size_t)w * h * 3);
    assert(orig && base && storage && rgb_base && rgb);
    uint8_t *img = storage + 32;
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            if (x < 27 && y < 21 && x % 9 && y % 7)
                orig[(h - 1 - y) * w + x] = (uint8_t)(128 + 7 * (y / 7 * 3 + x / 9));
    for (size_t i = 0; i < (size_t)w * h * 3; i++) rgb_base[i] = (uint8_t)(i % 251);
    if (k == 1) memcpy(base, orig, bytes);
    else assert(text_upscale(orig, w, h, k, true, f.cw, f.ch, base));  // (as glyphs_draw_sheet)

    unsigned x0 = (target % 3 * 9 + 1) * k, y0 = (target / 3 * 7 + 1) * k;
    unsigned sx = (from % 3 * 9 + 1) * k, sy = (from / 3 * 7 + 1) * k;
    unsigned bleed = 0;
    for (mode = KEEP; mode <= DRAW; mode++) {
        memset(storage, 0xa5, bytes + 64);
        assert(redraw_sheet(&f, orig, base, k, 0, img, k == 1 ? rgb_base : NULL, k == 1 ? rgb : NULL, no_face, -1, true)
               == (mode != KEEP));
        for (unsigned y = 0; y < H; y++)
            for (unsigned x = 0; x < W; x++) {
                size_t p = (size_t)(H - 1 - y) * W + x;
                bool inside = x >= x0 && x < x0 + 8 * k && y >= y0 && y < y0 + 6 * k;
                // (its own gutter, on its left and above it: the one after it is the next cell's)
                bool border = !inside && x >= x0 - k && x < x0 + 8 * k && y >= y0 - k && y < y0 + 6 * k;
                uint8_t expected = base[p];
                if (mode == DRAW && border) {
                    bleed += base[p] != 0;
                    result->dirty += img[p] != 0;
                } else if (mode == COPY && border) {  // (the copied cell's: not the old icon's)
                    result->dirty += img[p] != base[(size_t)(H - 1 - (sy + y - y0)) * W + sx + x - x0];
                } else if (inside && mode != KEEP) {
                    if (mode == DRAW) expected = x == x0 + 4 * k && y == y0 + 3 * k ? 255 : 0;
                    else expected = base[(size_t)(H - 1 - (sy + y - y0)) * W + sx + x - x0];
                    result->interior += img[p] != expected;
                } else result->outside += img[p] != expected;
                if (k == 1)
                    for (unsigned c = 0; c < 3; c++) {
                        uint8_t colour = rgb_base[p * 3 + c];
                        if (inside && mode == DRAW) colour = 255;
                        if (inside && mode == COPY)
                            colour = rgb_base[((size_t)(H - 1 - (sy + y - y0)) * W + sx + x - x0) * 3 + c];
                        result->rgb += rgb[p * 3 + c] != colour;
                    }
            }
        for (unsigned i = 0; i < 32; i++) result->guards += storage[i] != 0xa5 || img[bytes + i] != 0xa5;
        result->cases++;
    }
    assert(k != 4 || bleed);  // at 4x the real upscaler must reproduce the stale grey border
    free(rgb), free(rgb_base), free(storage), free(base), free(orig);
}

int main(void) {
    bool failed = false;
    for (unsigned k = 1; k <= 4; k *= 2) {
        Result r = {0};
        for (unsigned clipped = 0; clipped < 2; clipped++)
            for (unsigned target = 0; target < 9; target++) check_sheet(k, target, clipped, &r);
        bool bad = r.dirty || r.outside || r.interior || r.guards || r.rgb;
        printf("%ux: cases=%u dirty_margins=%u outside_changes=%u interior_errors=%u guard_errors=%u rgb_errors=%u %s\n",
               k, r.cases, r.dirty, r.outside, r.interior, r.guards, r.rgb, bad ? "FAIL" : "PASS");
        failed |= bad;
    }
    return failed ? 1 : 0;
}
