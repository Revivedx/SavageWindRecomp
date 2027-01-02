#include "../pc_cursor.h"
// Button icons for the device in use.
//
// BOTW draws its button prompts (HUD hints, menus, dialogs) as characters of its own bitmap font External_00.bffnt
// (Font/Font_*.sbfarc): 51 glyphs at U+E040..E091 in 50x50 cells of one BC4 sheet (A B X Y at E040..E043, L R ZL ZR at
// E044..E047, the d-pad E049 and E060..E065, Home E04A, Plus / Minus E04B / E04C, the sticks' directions and presses
// E050..E05B, the sticks E05D..E05F, then the console, arrows and marks). The prompts' text tags choose those characters at run time, so the sheet is
// what changes, not the texts. nn::font copies the sheet into a texture memory pool of its own; the texture is
// recognised by its size and contents, and on upload its texels are replaced by glyphs drawn here for the device in use,
// in the same cells and inside each original glyph's box (the game's widths stay): keycaps and mouse buttons from the
// keyboard bindings, Xbox, PlayStation or Steam Deck buttons through the controller bindings, or the game's own glyphs (moved
// between cells when the controller bindings differ from the defaults). Nothing of Nintendo's is shipped: shapes are
// drawn, labels set in Fira Sans (OFL, third_party/fonts).
//
// The texture goes up again whenever what to show changes (glyphs_generation: device, bindings, setting), so prompts
// already on screen change on the next frame.
//
// With Gameplay > Sharper text the sheet is drawn 2 or 4 times larger (glyphs_draw_sheet, into a larger image with mip
// levels: textures.c): the game stretches its 50-texel cells to about 70 pixels at 1440p for dialogue, more in menus.
//
// SAVAGEWIND_GLYPH_DUMP=1 saves each sheet as uploaded, the original beside it (build/glyph_sheet_<n>.pgm, bottom-up).
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "glyphs.h"
#include "hw_illust.h"
#include "../hle.h"
#include "../framepace.h"
#include "../game_sites.h"
#include "../input_bind.h"
#include "../paths.h"
#include "../rt.h"
#include "../settings.h"
#include "text_upscale.h"

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "../../third_party/imgui/imstb_truetype.h"

#define FMT_BC4 0x49
#define FMT_R8 0x01
#define CELL 50

// The game's sheet: 256x1024 BC4, 5 x 20 cells of 50x50 (51 apart). nn::font copies it into a texture memory pool of
// its own, so it is recognised by its contents (the same in every region and language).
// A button pack mod's own External_00 (Home > Better controllers: SWMM+ installs one with its icons kept) has a sheet of
// its own: other cell sizes and its own character map. pack: its glyph index of U+E040 + i (glyphs_pack_font).
#define PACK_CODES 0x60
// fmt: its NVN format (BC4; BC3 for a pack converted from a Wii U font stored in colour, the European one); hash: its
// bytes' FNV-1a as they can be in the texture.
#define PACK_HASHES 4
#define FMT_BC3 0x44
#define FMT_BC3_SRGB 0x48
typedef struct {
    uint32_t cols, rows, sheet_w, sheet_h, cw, ch, fmt;
    uint64_t bytes;
    bool pack;
    uint16_t idx[PACK_CODES];
    int nhash;
    uint64_t hash[PACK_HASHES];
} SheetFont;
static const SheetFont k_sheet = {5, 20, 256, 1024, 50, 50, 0x49, 0x20000ull, false, {0}, 0, {0}};
#define SHEET_HASH 0x726127a3b63fbd95ull  // FNV-1a of those bytes (External_00.bffnt from 0x2000, 1.8.2)
#define PACK_FONTS 3  // (the regions' fonts, one entry for each shape)
static SheetFont g_packs[PACK_FONTS];
static int g_npacks;

// Glyph index of U+E040..E091 (External_00.bffnt's character map), 0xffff: none
static uint16_t index_of(int code) {
    if (code >= 0xE040 && code <= 0xE04C) return (uint16_t)(code - 0xE040);
    if (code >= 0xE050 && code <= 0xE05B) return (uint16_t)(13 + code - 0xE050);
    if (code >= 0xE05D && code <= 0xE067) return (uint16_t)(25 + code - 0xE05D);
    if (code >= 0xE083 && code <= 0xE091) return (uint16_t)(36 + code - 0xE083);
    return 0xffff;
}

static uint64_t fnv1a(const uint8_t *p, uint64_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint64_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static uint16_t font_index(const SheetFont *f, int code) {
    if (!f->pack) return index_of(code);
    unsigned i = (unsigned)(code - 0xE040);
    return i < PACK_CODES ? f->idx[i] : 0xffff;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

void glyphs_pack_font(const uint8_t *f, size_t n) {
    if (!f) {  // (a boot without one)
        memset(g_packs, 0, sizeof g_packs);
        g_npacks = 0;
        return;
    }
    if (n < 0x14 || memcmp(f, "FFNT", 4)) return;
    SheetFont p = {0};
    memset(p.idx, 0xff, sizeof p.idx);
    uint32_t doff = 0;
    bool tglp = false;
    int mapped = 0;
    for (size_t o = rd16(f + 6); o + 8 <= n;) {  // (FFNT: its sections follow its header)
        uint32_t sz = rd32(f + o + 4);
        if (sz < 8 || o + sz > n) break;
        if (!memcmp(f + o, "TGLP", 4) && sz >= 0x20) {
            uint32_t fmt = rd16(f + o + 0x12);  // (nn::font's: 11 BC3, 12 BC4, 17 BC3 sRGB)
            if (f[o + 10] != 1 || (fmt != 12 && fmt != 11 && fmt != 17)) {  // (one sheet, as the game's)
                LOG("[glyphs] button pack font: %u sheets of format %u, left as it is\n", f[o + 10], fmt);
                return;
            }
            p.fmt = fmt == 12 ? FMT_BC4 : fmt == 11 ? FMT_BC3 : FMT_BC3_SRGB;
            p.cw = f[o + 8], p.ch = f[o + 9];
            p.cols = rd16(f + o + 0x14), p.rows = rd16(f + o + 0x16);
            p.sheet_w = rd16(f + o + 0x18), p.sheet_h = rd16(f + o + 0x1a);
            doff = rd32(f + o + 0x1c);
            tglp = true;
        } else if (!memcmp(f + o, "CMAP", 4) && sz >= 0x1a) {  // (first code, last code, method, next, its data at 0x18)
            uint32_t lo = rd32(f + o + 8), hi = rd32(f + o + 12), meth = rd16(f + o + 16);
            for (uint32_t c = lo; c <= hi && c < 0xE040 + PACK_CODES; c++) {
                if (c < 0xE040) continue;
                uint16_t gi = 0xffff;
                if (meth == 0) gi = (uint16_t)(rd16(f + o + 0x18) + c - lo);  // (direct)
                else if (meth == 1 && 0x18 + 2 * (size_t)(c - lo) + 2 <= sz) gi = rd16(f + o + 0x18 + 2 * (c - lo));  // (table)
                if (gi != 0xffff) p.idx[c - 0xE040] = gi, mapped++;
            }
        }
        o += sz;
    }
    if (!tglp || !mapped || !p.cw || !p.ch || p.cw > CELL || p.ch > CELL || p.cols * (p.cw + 1) > p.sheet_w ||
        p.rows * (p.ch + 1) > p.sheet_h || p.sheet_w % 4 || p.sheet_h % 4) {
        LOG("[glyphs] button pack font: not a sheet of icons as the game's, left as it is\n");
        return;
    }
    p.bytes = (uint64_t)p.sheet_w * p.sheet_h / (p.fmt == FMT_BC4 ? 2 : 1);
    p.pack = true;
    SheetFont *e = NULL;  // (the same shape from another region: its bytes join that one's)
    for (int i = 0; i < g_npacks && !e; i++)
        if (g_packs[i].fmt == p.fmt && g_packs[i].cw == p.cw && g_packs[i].ch == p.ch && g_packs[i].sheet_w == p.sheet_w &&
            g_packs[i].sheet_h == p.sheet_h && !memcmp(g_packs[i].idx, p.idx, sizeof p.idx))
            e = &g_packs[i];
    if (!e && g_npacks == PACK_FONTS) return;
    if (!e) e = &g_packs[g_npacks++], *e = p;
    // the sheet's bytes as in the texture: where the font says, or a page after (the game's own: 0x2000 for 0x1000)
    uint32_t offs[] = {doff, doff + 0x1000, 0x1000, 0x2000};
    for (int i = 0; i < 4 && e->nhash < PACK_HASHES; i++) {
        if (offs[i] + p.bytes > n) continue;
        uint64_t h = fnv1a(f + offs[i], p.bytes);
        bool have = false;
        for (int j = 0; j < e->nhash; j++) have |= e->hash[j] == h;
        if (!have) e->hash[e->nhash++] = h;
    }
    LOG("[glyphs] button pack font: %ux%u %s sheet, %ux%u cells, %d icons; its icons follow the bindings\n", p.sheet_w,
        p.sheet_h, p.fmt == FMT_BC4 ? "BC4" : "BC3", p.cw, p.ch, mapped);
}

bool glyphs_sheet_dims(uint32_t w, uint32_t h) {
    if (w == k_sheet.sheet_w && h == k_sheet.sheet_h) return true;
    for (int i = 0; i < g_npacks; i++)
        if (w == g_packs[i].sheet_w && h == g_packs[i].sheet_h) return true;
    return false;
}

// ---- BC4
// (bpb: a block's bytes; 16 for BC3, whose alpha is a BC4 block, followed by a BC1 block of colour)
static void bc4_decode(const uint8_t *lin, uint32_t wb, uint32_t hb, uint8_t *img, uint32_t bpb) {
    uint32_t w = wb * 4;
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            const uint8_t *b = lin + ((uint64_t)by * wb + bx) * bpb;
            uint8_t r0 = b[0], r1 = b[1], pal[8] = {r0, r1};
            if (r0 > r1) for (int i = 1; i < 7; i++) pal[i + 1] = (uint8_t)(((7 - i) * r0 + i * r1) / 7);
            else { for (int i = 1; i < 5; i++) pal[i + 1] = (uint8_t)(((5 - i) * r0 + i * r1) / 5); pal[6] = 0, pal[7] = 255; }
            uint64_t bits = 0;
            for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
            for (int i = 0; i < 16; i++) img[(uint64_t)(by * 4 + i / 4) * w + bx * 4 + i % 4] = pal[(bits >> (3 * i)) & 7];
        }
}

static void bc4_encode(const uint8_t *img, uint32_t wb, uint32_t hb, uint8_t *lin, uint32_t bpb) {
    uint32_t w = wb * 4;
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            uint8_t v[16], lo = 255, hi = 0;
            for (int i = 0; i < 16; i++) {
                v[i] = img[(uint64_t)(by * 4 + i / 4) * w + bx * 4 + i % 4];
                if (v[i] < lo) lo = v[i];
                if (v[i] > hi) hi = v[i];
            }
            uint8_t *b = lin + ((uint64_t)by * wb + bx) * bpb;
            uint64_t bits = 0;
            if (hi > lo) {  // 8-value mode: r0 = hi > r1 = lo; t = 0 (hi) .. 7 (lo) -> index 0, 2..7, 1
                for (int i = 0; i < 16; i++) {
                    int t = ((hi - v[i]) * 7 + (hi - lo) / 2) / (hi - lo);
                    bits |= (uint64_t)(t == 0 ? 0 : t == 7 ? 1 : t + 1) << (3 * i);
                }
            }
            b[0] = hi, b[1] = lo;
            for (int i = 0; i < 6; i++) b[2 + i] = (uint8_t)(bits >> (8 * i));
        }
}

// ---- BC3's colour (BC1 blocks at +8 of each 16-byte block): rgb, 3 bytes a pixel
static void rgb565(uint16_t c, uint8_t *o) { o[0] = (uint8_t)((c >> 11) * 255 / 31), o[1] = (uint8_t)(((c >> 5) & 63) * 255 / 63), o[2] = (uint8_t)((c & 31) * 255 / 31); }

static void bc1_decode(const uint8_t *lin, uint32_t wb, uint32_t hb, uint8_t *rgb) {
    uint32_t w = wb * 4;
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            const uint8_t *b = lin + ((uint64_t)by * wb + bx) * 16 + 8;
            uint8_t pal[4][3];
            rgb565(rd16(b), pal[0]), rgb565(rd16(b + 2), pal[1]);
            bool four = rd16(b) > rd16(b + 2);
            for (int c = 0; c < 3; c++) {
                pal[2][c] = (uint8_t)(four ? (2 * pal[0][c] + pal[1][c]) / 3 : (pal[0][c] + pal[1][c]) / 2);
                pal[3][c] = (uint8_t)(four ? (pal[0][c] + 2 * pal[1][c]) / 3 : 0);
            }
            uint32_t bits = rd32(b + 4);
            for (int i = 0; i < 16; i++)
                memcpy(rgb + ((uint64_t)(by * 4 + i / 4) * w + bx * 4 + i % 4) * 3, pal[(bits >> (2 * i)) & 3], 3);
        }
}

static uint16_t to565(const uint8_t *c) { return (uint16_t)((c[0] * 31 + 127) / 255 << 11 | (c[1] * 63 + 127) / 255 << 5 | (c[2] * 31 + 127) / 255); }

// (the block's brightest and darkest pixels as its ends, each pixel the nearest of the four along them)
static void bc1_encode(const uint8_t *rgb, uint32_t wb, uint32_t hb, uint8_t *lin) {
    uint32_t w = wb * 4;
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            const uint8_t *px[16];
            int lo = 0, hi = 0, l[16];
            for (int i = 0; i < 16; i++) {
                px[i] = rgb + ((uint64_t)(by * 4 + i / 4) * w + bx * 4 + i % 4) * 3;
                l[i] = px[i][0] * 2 + px[i][1] * 4 + px[i][2];
                if (l[i] < l[lo]) lo = i;
                if (l[i] > l[hi]) hi = i;
            }
            uint16_t c0 = to565(px[hi]), c1 = to565(px[lo]);
            uint32_t bits = 0;
            if (c0 < c1) { uint16_t t = c0; c0 = c1, c1 = t; }
            if (c0 != c1) {
                uint8_t e0[3], e1[3];
                rgb565(c0, e0), rgb565(c1, e1);
                int d[3] = {e1[0] - e0[0], e1[1] - e0[1], e1[2] - e0[2]}, dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
                for (int i = 0; i < 16; i++) {
                    int t = ((px[i][0] - e0[0]) * d[0] + (px[i][1] - e0[1]) * d[1] + (px[i][2] - e0[2]) * d[2]) * 3;
                    t = dd ? (t + dd / 2) / dd : 0;
                    t = t < 0 ? 0 : t > 3 ? 3 : t;  // (0 = c0 .. 3 = c1 -> indices 0, 2, 3, 1)
                    bits |= (uint32_t)(t == 0 ? 0 : t == 3 ? 1 : t == 1 ? 2 : 3) << (2 * i);
                }
            }
            uint8_t *b = lin + ((uint64_t)by * wb + bx) * 16 + 8;
            b[0] = (uint8_t)c0, b[1] = (uint8_t)(c0 >> 8), b[2] = (uint8_t)c1, b[3] = (uint8_t)(c1 >> 8);
            for (int i = 0; i < 4; i++) b[4 + i] = (uint8_t)(bits >> (8 * i));
        }
}

// ---- the cell canvas: coverage 0..1, y down. Shapes are placed in the cell's own units (50 x 50, the game's texels);
// the canvas has k pixels per unit: 1 for the game's sheet, more when Sharper text draws it larger (glyphs_draw_sheet)
typedef struct { int k, n; float *a; } Canvas;  // n = CELL * k pixels a side
typedef struct { float cx, cy, s, w; } Box;  // the original glyph's centre, height and width

static bool canvas_init(Canvas *c, int k) {
    c->k = k, c->n = CELL * k;
    c->a = calloc((size_t)c->n * c->n, sizeof *c->a);
    return c->a != NULL;
}
static void canvas_free(Canvas *c) { free(c->a), c->a = NULL; }
static float unit(const Canvas *c, int p) { return (p + 0.5f) / (float)c->k; }  // (a pixel's centre, in units)

typedef enum { SH_CIRCLE, SH_BOX, SH_SEG, SH_TRI } ShapeType;
typedef struct { ShapeType t; float p[6], r, ring; } Shape;  // ring > 0: only a band that thick on its edge

static float maxf(float a, float b) { return a > b ? a : b; }
static float minf(float a, float b) { return a < b ? a : b; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static float sd_seg(float px, float py, float ax, float ay, float bx, float by) {
    float dx = bx - ax, dy = by - ay, h = clampf(((px - ax) * dx + (py - ay) * dy) / maxf(dx * dx + dy * dy, 1e-6f), 0, 1);
    return hypotf(px - ax - dx * h, py - ay - dy * h);
}

static float sd(const Shape *s, float x, float y) {
    float d = 0;
    switch (s->t) {
    case SH_CIRCLE: d = hypotf(x - s->p[0], y - s->p[1]) - s->r; break;
    case SH_BOX: {  // centre, half sizes, corner radius r
        float qx = fabsf(x - s->p[0]) - s->p[2] + s->r, qy = fabsf(y - s->p[1]) - s->p[3] + s->r;
        d = hypotf(maxf(qx, 0), maxf(qy, 0)) + minf(maxf(qx, qy), 0) - s->r;
        break;
    }
    case SH_SEG: d = sd_seg(x, y, s->p[0], s->p[1], s->p[2], s->p[3]) - s->r; break;
    case SH_TRI: {  // three corners (any order)
        float e = minf(minf(sd_seg(x, y, s->p[0], s->p[1], s->p[2], s->p[3]), sd_seg(x, y, s->p[2], s->p[3], s->p[4], s->p[5])),
                       sd_seg(x, y, s->p[4], s->p[5], s->p[0], s->p[1]));
        float c1 = (s->p[2] - s->p[0]) * (y - s->p[1]) - (s->p[3] - s->p[1]) * (x - s->p[0]);
        float c2 = (s->p[4] - s->p[2]) * (y - s->p[3]) - (s->p[5] - s->p[3]) * (x - s->p[2]);
        float c3 = (s->p[0] - s->p[4]) * (y - s->p[5]) - (s->p[1] - s->p[5]) * (x - s->p[4]);
        bool in = (c1 >= 0 && c2 >= 0 && c3 >= 0) || (c1 <= 0 && c2 <= 0 && c3 <= 0);
        d = (in ? -e : e) - s->r;
        break;
    }
    }
    return s->ring > 0 ? fabsf(d) - s->ring : d;
}

// The coverage of a pixel whose centre is d units outside a shape: a ramp one pixel wide across the edge
static float cover(const Canvas *c, float d) { return clampf(0.5f - d * c->k, 0, 1); }

// The pixels a shape can touch (its bounds and a unit more): fill and cut leave the others as they are, so at 4x
// a glyph costs about what the whole cell did at 1x
static void bounds(const Canvas *c, const Shape *s, int *x0, int *y0, int *x1, int *y1) {
    float lx, ly, hx, hy, m = s->r + (s->ring > 0 ? s->ring : 0) + 1;
    switch (s->t) {
    case SH_CIRCLE: lx = hx = s->p[0], ly = hy = s->p[1]; break;
    case SH_BOX: lx = s->p[0] - s->p[2], hx = s->p[0] + s->p[2], ly = s->p[1] - s->p[3], hy = s->p[1] + s->p[3], m -= s->r; break;
    case SH_SEG: lx = minf(s->p[0], s->p[2]), hx = maxf(s->p[0], s->p[2]), ly = minf(s->p[1], s->p[3]), hy = maxf(s->p[1], s->p[3]); break;
    default:
        lx = minf(minf(s->p[0], s->p[2]), s->p[4]), hx = maxf(maxf(s->p[0], s->p[2]), s->p[4]);
        ly = minf(minf(s->p[1], s->p[3]), s->p[5]), hy = maxf(maxf(s->p[1], s->p[3]), s->p[5]);
        break;
    }
    *x0 = (int)clampf(floorf((lx - m) * c->k), 0, (float)c->n), *x1 = (int)clampf(ceilf((hx + m) * c->k), 0, (float)c->n);
    *y0 = (int)clampf(floorf((ly - m) * c->k), 0, (float)c->n), *y1 = (int)clampf(ceilf((hy + m) * c->k), 0, (float)c->n);
}
static void fill(Canvas *c, Shape s) {
    int x0, y0, x1, y1;
    bounds(c, &s, &x0, &y0, &x1, &y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) c->a[y * c->n + x] = maxf(c->a[y * c->n + x], cover(c, sd(&s, unit(c, x), unit(c, y))));
}
static void cut(Canvas *c, Shape s) {
    int x0, y0, x1, y1;
    bounds(c, &s, &x0, &y0, &x1, &y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) c->a[y * c->n + x] *= 1 - cover(c, sd(&s, unit(c, x), unit(c, y)));
}
static Shape circle(float x, float y, float r) { return (Shape){SH_CIRCLE, {x, y}, r, 0}; }
static Shape box(float x, float y, float hw, float hh, float r) { return (Shape){SH_BOX, {x, y, hw, hh}, r, 0}; }
static Shape seg(float ax, float ay, float bx, float by, float r) { return (Shape){SH_SEG, {ax, ay, bx, by}, r, 0}; }
static Shape tri(float ax, float ay, float bx, float by, float cx, float cy) { return (Shape){SH_TRI, {ax, ay, bx, by, cx, cy}, 0, 0}; }
static Shape ring(Shape s, float t) { s.ring = t; return s; }

// ---- text (Fira Sans SemiBold)
static stbtt_fontinfo g_font;
static int g_font_state;  // 1 loaded, -1 missing

static void font_load(void) {
    g_font_state = -1;
    char path[1100];
    if (!rt_resource("FiraSans-SemiBold.ttf", "third_party/fonts/FiraSans/FiraSans-SemiBold.ttf", path, sizeof path)) {
        LOG("[glyphs] Fira Sans not found: button labels left out\n");
        return;
    }
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *d = malloc((size_t)n);
    if (fread(d, 1, (size_t)n, f) != (size_t)n || !stbtt_InitFont(&g_font, d, stbtt_GetFontOffsetForIndex(d, 0))) {
        fclose(f);
        free(d);
        return;
    }
    fclose(f);
    g_font_state = 1;  // (d stays: stbtt reads it)
}
static bool font_ready(void) {  // (icons are drawn on two threads: glyphs_sheet_draw)
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, font_load);
    return g_font_state > 0;
}

// The text's capitals cap_h tall (less if it is wider than max_w), centred on (cx, cy): coverage into t (sizes in
// units, set at t's own resolution: its letters are drawn from the outlines, not enlarged)
static void text(Canvas *t, const char *s, float cx, float cy, float cap_h, float max_w) {
    memset(t->a, 0, (size_t)t->n * t->n * sizeof *t->a);
    if (!font_ready() || !*s) return;
    cx *= t->k, cy *= t->k, cap_h *= t->k, max_w *= t->k;  // (pixels from here on)
    int cap_y0, cap_y1, x0, x1;  // the height of "H" gives the scale for capitals
    stbtt_GetCodepointBox(&g_font, 'H', &x0, &cap_y0, &x1, &cap_y1);
    float scale = cap_h / (float)(cap_y1 > 0 ? cap_y1 : 700);
    float width = 0;
    for (const char *p = s; *p; p++) {
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&g_font, (unsigned char)*p, &adv, &lsb);
        width += adv * scale;
        if (p[1]) width += stbtt_GetCodepointKernAdvance(&g_font, (unsigned char)*p, (unsigned char)p[1]) * scale;
    }
    if (width > max_w) scale *= max_w / width, width = max_w;
    float pen = cx - width / 2, base = cy + cap_y1 * scale / 2;
    for (const char *p = s; *p; p++) {
        int cp = (unsigned char)*p, bx0, by0, bx1, by1, adv, lsb;
        float sx = pen - floorf(pen);
        stbtt_GetCodepointBitmapBoxSubpixel(&g_font, cp, scale, scale, sx, 0, &bx0, &by0, &bx1, &by1);
        int bw = bx1 - bx0, bh = by1 - by0;
        unsigned char *bm = bw > 0 && bh > 0 && bw <= 4 * t->n && bh <= 4 * t->n ? malloc((size_t)bw * bh) : NULL;
        if (bm) {
            stbtt_MakeCodepointBitmapSubpixel(&g_font, bm, bw, bh, bw, scale, scale, sx, 0, cp);
            int ox = (int)floorf(pen) + bx0, oy = (int)lroundf(base) + by0;
            for (int y = 0; y < bh; y++)
                for (int x = 0; x < bw; x++) {
                    int X = ox + x, Y = oy + y;
                    if (X >= 0 && X < t->n && Y >= 0 && Y < t->n)
                        t->a[Y * t->n + X] = maxf(t->a[Y * t->n + X], bm[y * bw + x] / 255.0f);
                }
            free(bm);
        }
        stbtt_GetCodepointHMetrics(&g_font, cp, &adv, &lsb);
        pen += adv * scale;
        if (p[1]) pen += stbtt_GetCodepointKernAdvance(&g_font, cp, (unsigned char)p[1]) * scale;
    }
}
static void erase(Canvas *c, const Canvas *t) { for (int i = 0; i < c->n * c->n; i++) c->a[i] *= 1 - t->a[i]; }

// ---- icons
enum { DIR_U = 1, DIR_D = 2, DIR_L = 4, DIR_R = 8 };

static void cut_text(Canvas *c, const char *s, float cx, float cy, float cap, float max_w) {
    Canvas t;
    if (!canvas_init(&t, c->k)) return;
    text(&t, s, cx, cy, cap, max_w);
    erase(c, &t);
    canvas_free(&t);
}

// A filled round button with its letter cut out (Xbox face buttons, stick presses)
static void round_label(Canvas *c, Box b, const char *s) {
    float r = b.s / 2;
    fill(c, circle(b.cx, b.cy, r));
    cut_text(c, s, b.cx, b.cy, b.s * (strlen(s) > 1 ? 0.36f : 0.5f), b.s * 0.72f);
}

// A filled rounded tab with its label cut out (shoulders, triggers, other buttons)
static void tab_label(Canvas *c, Box b, const char *s) {
    float hw = minf(b.w / 2, b.s * 0.56f), hh = b.s * 0.36f;
    fill(c, box(b.cx, b.cy, hw, hh, b.s * 0.14f));
    cut_text(c, s, b.cx, b.cy, b.s * 0.38f, hw * 2 - b.s * 0.18f);
}

// PlayStation face buttons: cross, circle, square, triangle cut out of a filled circle
static void ps_face(Canvas *c, Box b, int host) {
    float r = b.s / 2, t = b.s * 0.06f, k = b.s * 0.2f, x = b.cx, y = b.cy;
    fill(c, circle(x, y, r));
    switch (host) {
    case SDL_GAMEPAD_BUTTON_SOUTH: cut(c, seg(x - k, y - k, x + k, y + k, t)); cut(c, seg(x - k, y + k, x + k, y - k, t)); break;
    case SDL_GAMEPAD_BUTTON_EAST: cut(c, ring(circle(x, y, k * 1.05f), t)); break;
    case SDL_GAMEPAD_BUTTON_WEST: cut(c, ring(box(x, y, k * 0.95f, k * 0.95f, 0), t)); break;
    default: {
        Shape tr = tri(x, y - k * 1.15f, x - k * 1.1f, y + k * 0.8f, x + k * 1.1f, y + k * 0.8f);
        cut(c, ring(tr, t));
        break;
    }
    }
}

// Xbox Menu / View, PlayStation Options / Create
static void menu_button(Canvas *c, Box b, bool start, bool ps) {
    float x = b.cx, y = b.cy, s = b.s, t = s * 0.045f;
    if (ps) fill(c, box(x, y, minf(b.w / 2, s * 0.5f), s * 0.3f, s * 0.3f));
    else fill(c, circle(x, y, s / 2));
    if (start) {  // three lines
        float w = ps ? s * 0.2f : s * 0.19f;
        for (int i = -1; i <= 1; i++) cut(c, seg(x - w, y + i * s * (ps ? 0.11f : 0.14f), x + w, y + i * s * (ps ? 0.11f : 0.14f), t));
    } else if (ps) {  // Create: three rays
        cut(c, seg(x, y - s * 0.16f, x, y + s * 0.13f, t));
        for (int i = -1; i <= 1; i += 2)
            cut(c, seg(x + i * s * 0.24f, y - s * 0.06f, x + i * s * 0.13f, y + s * 0.13f, t));
    } else {  // two overlapping windows
        cut(c, ring(box(x - s * 0.05f, y - s * 0.05f, s * 0.12f, s * 0.1f, 0), t));
        cut(c, ring(box(x + s * 0.06f, y + s * 0.06f, s * 0.12f, s * 0.1f, 0), t));
    }
}

// A PlayStation d-pad (#937): four separate buttons, each a bar with a point toward the middle and an arrow pointing
// out; the ones in mask filled (their arrow cut out), the rest outlined (their arrow too)
static void dpad_ps(Canvas *c, Box b, int mask) {
    float x = b.cx, y = b.cy, s = b.s, t = s * 0.03f;  // (thinner than the cross's: four small buttons)
    float out = s * 0.48f, base = s * 0.2f, in = s * 0.08f, hw = s * 0.15f;  // (outer end, where the point starts, its tip)
    static const int dirs[4] = {DIR_U, DIR_D, DIR_L, DIR_R};
    static const float vx[4] = {0, 0, -1, 1}, vy[4] = {-1, 1, 0, 0};
    for (int i = 0; i < 4; i++) {
        float ux = vx[i], uy = vy[i], px = -uy, py = ux, mid = (out + base) / 2, half = (out - base) / 2;
        Shape bar = ux ? box(x + ux * mid, y, half, hw, s * 0.03f) : box(x, y + uy * mid, hw, half, s * 0.03f);
        Shape tip = tri(x + ux * in, y + uy * in, x + ux * base + px * hw, y + uy * base + py * hw,
                        x + ux * base - px * hw, y + uy * base - py * hw);
        bool on = mask & dirs[i];
        if (on) {
            fill(c, bar);
            fill(c, tip);
        } else {  // (the outline of bar and point as one shape)
            Shape all = ring(box(x, y, out, out, 0), t);
            int x0, y0, x1, y1;
            bounds(c, &all, &x0, &y0, &x1, &y1);
            for (int py_ = y0; py_ < y1; py_++)
                for (int px_ = x0; px_ < x1; px_++) {
                    float X = unit(c, px_), Y = unit(c, py_), d = fabsf(minf(sd(&bar, X, Y), sd(&tip, X, Y))) - t;
                    c->a[py_ * c->n + px_] = maxf(c->a[py_ * c->n + px_], cover(c, d));
                }
        }
        float m = mid + s * 0.01f, k = s * 0.065f;  // (the arrow: a small triangle in the bar, pointing out)
        Shape arrow = tri(x + ux * (m + k), y + uy * (m + k), x + ux * (m - k * 0.6f) + px * k, y + uy * (m - k * 0.6f) + py * k,
                          x + ux * (m - k * 0.6f) - px * k, y + uy * (m - k * 0.6f) - py * k);
        if (on) cut(c, arrow);
        else fill(c, ring(arrow, t * 0.6f));  // (an unlit button: its arrow outlined too, so the lit one stands out)
    }
}

// A d-pad: the arms in mask filled, the rest outlined
static void dpad(Canvas *c, Box b, int mask) {
    float x = b.cx, y = b.cy, L = b.s * 0.48f, w = b.s * 0.17f, t = b.s * 0.045f, r = b.s * 0.05f;
    Shape h = box(x, y, L, w, r), v = box(x, y, w, L, r);
    if (mask == (DIR_U | DIR_D | DIR_L | DIR_R)) {
        fill(c, h);
        fill(c, v);
        cut(c, circle(x, y, w * 0.55f));
        return;
    }
    Shape all = ring(box(x, y, L, L, 0), t);
    int x0, y0, x1, y1;
    bounds(c, &all, &x0, &y0, &x1, &y1);
    for (int py = y0; py < y1; py++)  // the cross's outline (both bars as one shape)
        for (int px = x0; px < x1; px++) {
            float X = unit(c, px), Y = unit(c, py), d = fabsf(minf(sd(&h, X, Y), sd(&v, X, Y))) - t;
            c->a[py * c->n + px] = maxf(c->a[py * c->n + px], cover(c, d));
        }
    if (mask & DIR_U) fill(c, box(x, y - L / 2 - w / 2, w, L / 2 - w / 2 + r, r));
    if (mask & DIR_D) fill(c, box(x, y + L / 2 + w / 2, w, L / 2 - w / 2 + r, r));
    if (mask & DIR_L) fill(c, box(x - L / 2 - w / 2, y, L / 2 - w / 2 + r, w, r));
    if (mask & DIR_R) fill(c, box(x + L / 2 + w / 2, y, L / 2 - w / 2 + r, w, r));
}

static Shape arrow(float x, float y, float k, int dir) {  // a triangle pointing dir, k: its half size
    switch (dir) {
    case DIR_U: return tri(x, y - k, x - k, y + k * 0.7f, x + k, y + k * 0.7f);
    case DIR_D: return tri(x, y + k, x - k, y - k * 0.7f, x + k, y - k * 0.7f);
    case DIR_L: return tri(x - k, y, x + k * 0.7f, y - k, x + k * 0.7f, y + k);
    default: return tri(x + k, y, x - k * 0.7f, y - k, x - k * 0.7f, y + k);
    }
}

// A keycap with its label (or arrows: dirs) cut out; wide labels get a wider key
static void keycap(Canvas *c, Box b, const char *label, int dirs) {
    float hh = b.s * 0.42f, hw = (label && strlen(label) > 1) ? minf(b.w / 2, b.s * 0.6f) : hh;
    if (!label && dirs && (dirs & (dirs - 1))) hw = minf(b.w / 2, b.s * 0.6f);
    fill(c, box(b.cx, b.cy, hw, hh, b.s * 0.12f));
    if (label) {
        cut_text(c, label, b.cx, b.cy, b.s * (strlen(label) > 1 ? 0.34f : 0.46f), hw * 2 - b.s * 0.16f);
        return;
    }
    int n = 0, d[4];
    for (int i = 0; i < 4; i++) if (dirs & (1 << i)) d[n++] = 1 << i;
    float k = b.s * (n == 1 ? 0.17f : 0.12f);
    if (n == 4) {  // the arrow cluster
        cut(c, arrow(b.cx, b.cy - k * 1.6f, k * 0.8f, DIR_U));
        cut(c, arrow(b.cx, b.cy + k * 1.6f, k * 0.8f, DIR_D));
        cut(c, arrow(b.cx - k * 1.9f, b.cy, k * 0.8f, DIR_L));
        cut(c, arrow(b.cx + k * 1.9f, b.cy, k * 0.8f, DIR_R));
    } else {
        for (int i = 0; i < n; i++) cut(c, arrow(b.cx + (n > 1 ? (i ? 1 : -1) * k * 1.5f : 0), b.cy, k, d[i]));
    }
}

// A mouse: button 1 left, 2 middle, 3 right, 4 / 5 the side buttons; 0 none. dirs: arrows around it (movement)
static void mouse(Canvas *c, Box b, int button, int dirs) {
    float sc = dirs ? 0.7f : 1, x = b.cx, y = b.cy, hw = b.s * 0.29f * sc, hh = b.s * 0.45f * sc, t = b.s * 0.05f;
    float split = y - hh * 0.15f;
    Shape body = box(x, y, hw, hh, hw);
    fill(c, ring(body, t));
    fill(c, seg(x - hw, split, x + hw, split, t * 0.8f));
    fill(c, seg(x, y - hh, x, split, t * 0.8f));
    int x0, y0, x1, y1;
    bounds(c, &body, &x0, &y0, &x1, &y1);
    for (int py = y0; py < y1; py++)
        for (int px = x0; px < x1; px++) {
            float X = unit(c, px), Y = unit(c, py), d = sd(&body, X, Y);
            if (button == 1) d = maxf(d, maxf(X - x, Y - split));
            else if (button == 3) d = maxf(d, maxf(x - X, Y - split));
            else if (button == 4 || button == 5) d = maxf(d, maxf(X - (x - hw * 0.3f), fabsf(Y - (y + hh * (button == 4 ? 0.2f : 0.55f))) - hh * 0.14f));
            else continue;
            c->a[py * c->n + px] = maxf(c->a[py * c->n + px], cover(c, d));
        }
    if (button == 2) fill(c, seg(x, y - hh * 0.62f, x, y - hh * 0.32f, hw * 0.32f));
    float k = b.s * 0.09f, g = b.s * 0.08f;
    if (dirs & DIR_U) fill(c, arrow(x, y - hh - g, k, DIR_U));
    if (dirs & DIR_D) fill(c, arrow(x, y + hh + g, k, DIR_D));
    if (dirs & DIR_L) fill(c, arrow(x - hw - g * 1.4f, y, k, DIR_L));
    if (dirs & DIR_R) fill(c, arrow(x + hw + g * 1.4f, y, k, DIR_R));
}

// ---- what each glyph shows
// G_LETTER: a dim letter of the HUD's button diamond (glyphs_letter_code), the controller's button in its place
enum { G_KEEP, G_BUTTON, G_DPAD, G_LSTICK, G_RSTICK, G_LETTER };
typedef struct { uint8_t kind, arg; } Meaning;

// The diamond's letters A B X Y: cells no prompt uses (the two empty squares, the power button, the second up-left
// arrow), each drawn inside the box of the letter it stands for
static const int k_letter_code[4] = {0xE090, 0xE091, 0xE048, 0xE08E};
int glyphs_letter_code(int btn) { return btn >= 0 && btn < 4 ? k_letter_code[btn] : 0xE040; }
int glyphs_letter_index(int btn) { return index_of(glyphs_letter_code(btn)); }

static Meaning meaning(int code) {
    for (int i = 0; i < 4; i++)
        if (code == k_letter_code[i]) return (Meaning){G_LETTER, (uint8_t)(BIND_A + i)};
    switch (code) {
    case 0xE040: case 0xE041: case 0xE042: case 0xE043: return (Meaning){G_BUTTON, (uint8_t)(BIND_A + code - 0xE040)};
    case 0xE044: return (Meaning){G_BUTTON, BIND_L};
    case 0xE045: return (Meaning){G_BUTTON, BIND_R};
    case 0xE046: return (Meaning){G_BUTTON, BIND_ZL};
    case 0xE047: return (Meaning){G_BUTTON, BIND_ZR};
    case 0xE04B: return (Meaning){G_BUTTON, BIND_PLUS};
    case 0xE04C: return (Meaning){G_BUTTON, BIND_MINUS};
    case 0xE056: return (Meaning){G_BUTTON, BIND_LSTICK};
    case 0xE057: return (Meaning){G_BUTTON, BIND_RSTICK};
    case 0xE049: return (Meaning){G_DPAD, DIR_U | DIR_D | DIR_L | DIR_R};
    case 0xE060: return (Meaning){G_DPAD, DIR_U};
    case 0xE061: return (Meaning){G_DPAD, DIR_D};
    case 0xE062: return (Meaning){G_DPAD, DIR_L};
    case 0xE063: return (Meaning){G_DPAD, DIR_R};
    case 0xE064: return (Meaning){G_DPAD, DIR_U | DIR_D};
    case 0xE065: return (Meaning){G_DPAD, DIR_L | DIR_R};
    case 0xE05E: return (Meaning){G_LSTICK, DIR_U | DIR_D | DIR_L | DIR_R};
    case 0xE052: return (Meaning){G_LSTICK, DIR_U};
    case 0xE050: return (Meaning){G_LSTICK, DIR_D};
    case 0xE054: return (Meaning){G_LSTICK, DIR_L | DIR_R};
    case 0xE058: return (Meaning){G_LSTICK, DIR_R};
    case 0xE05A: return (Meaning){G_LSTICK, DIR_L};
    case 0xE05F: return (Meaning){G_RSTICK, DIR_U | DIR_D | DIR_L | DIR_R};
    case 0xE05D: return (Meaning){G_RSTICK, DIR_U | DIR_D};
    case 0xE053: return (Meaning){G_RSTICK, DIR_U};
    case 0xE051: return (Meaning){G_RSTICK, DIR_D};
    case 0xE055: return (Meaning){G_RSTICK, DIR_L | DIR_R};
    case 0xE059: return (Meaning){G_RSTICK, DIR_R};
    case 0xE05B: return (Meaning){G_RSTICK, DIR_L};
    default: return (Meaning){G_KEEP, 0};  // (the power button, Home, the console, arrows and marks)
    }
}

static const int k_dpad_slot[4] = {BIND_UP, BIND_DOWN, BIND_LEFT, BIND_RIGHT};  // (DIR_U, DIR_D, DIR_L, DIR_R order)
static const int k_dpad_host[4] = {SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT,
                                   SDL_GAMEPAD_BUTTON_DPAD_RIGHT};
static int dir_index(int dir) { return dir == DIR_U ? 0 : dir == DIR_D ? 1 : dir == DIR_L ? 2 : 3; }

// The game's own glyph for a controller button by position (Nintendo names), 0: none
static int nintendo_code(int host) {
    switch (host) {
    case SDL_GAMEPAD_BUTTON_EAST: return 0xE040;
    case SDL_GAMEPAD_BUTTON_SOUTH: return 0xE041;
    case SDL_GAMEPAD_BUTTON_NORTH: return 0xE042;
    case SDL_GAMEPAD_BUTTON_WEST: return 0xE043;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return 0xE044;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return 0xE045;
    case PADB_LTRIGGER: return 0xE046;
    case PADB_RTRIGGER: return 0xE047;
    case SDL_GAMEPAD_BUTTON_START: return 0xE04B;
    case SDL_GAMEPAD_BUTTON_BACK: return 0xE04C;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return 0xE056;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return 0xE057;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return 0xE060;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return 0xE061;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return 0xE062;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return 0xE063;
    case SDL_GAMEPAD_BUTTON_GUIDE: return 0xE04A;
    default: return 0;
    }
}

// A pack's glyph for a controller button (its icons are drawn for the Switch's buttons by position, as the game's)
static int pack_code(int host) { return nintendo_code(host); }

// A controller button as an Xbox / PlayStation icon
static void pad_button(Canvas *c, Box b, int host, int fam) {
    bool ps = fam == 2, num = ps || fam == 3;  // (the Steam Deck: Xbox's letters, numbered shoulders and sticks)
    switch (host) {
    case SDL_GAMEPAD_BUTTON_SOUTH: case SDL_GAMEPAD_BUTTON_EAST: case SDL_GAMEPAD_BUTTON_WEST: case SDL_GAMEPAD_BUTTON_NORTH:
        if (ps) ps_face(c, b, host);
        else round_label(c, b, host == SDL_GAMEPAD_BUTTON_SOUTH ? "A" : host == SDL_GAMEPAD_BUTTON_EAST ? "B" :
                               host == SDL_GAMEPAD_BUTTON_WEST ? "X" : "Y");
        return;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: tab_label(c, b, num ? "L1" : "LB"); return;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: tab_label(c, b, num ? "R1" : "RB"); return;
    case PADB_LTRIGGER: tab_label(c, b, num ? "L2" : "LT"); return;
    case PADB_RTRIGGER: tab_label(c, b, num ? "R2" : "RT"); return;
    case SDL_GAMEPAD_BUTTON_START: menu_button(c, b, true, ps); return;
    case SDL_GAMEPAD_BUTTON_BACK: menu_button(c, b, false, ps); return;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: round_label(c, b, num ? "L3" : "LS"); return;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: round_label(c, b, num ? "R3" : "RS"); return;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: (ps ? dpad_ps : dpad)(c, b, DIR_U); return;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: (ps ? dpad_ps : dpad)(c, b, DIR_D); return;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: (ps ? dpad_ps : dpad)(c, b, DIR_L); return;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: (ps ? dpad_ps : dpad)(c, b, DIR_R); return;
    default: tab_label(c, b, bind_pad_label(host, fam)); return;
    }
}

// A key's short label ("Ctrl", "Space"), NULL for the arrow keys (*dir set)
static const char *key_short(int sc, int *dir) {
    static _Thread_local char buf[16];
    *dir = 0;
    switch (sc) {
    case SDL_SCANCODE_UP: *dir = DIR_U; return NULL;
    case SDL_SCANCODE_DOWN: *dir = DIR_D; return NULL;
    case SDL_SCANCODE_LEFT: *dir = DIR_L; return NULL;
    case SDL_SCANCODE_RIGHT: *dir = DIR_R; return NULL;
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return "Shift";
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return "Ctrl";
    case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return "Alt";
    case SDL_SCANCODE_LGUI: case SDL_SCANCODE_RGUI: return "Win";
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return "Enter";
    case SDL_SCANCODE_ESCAPE: return "Esc";
    case SDL_SCANCODE_BACKSPACE: return "Bksp";
    case SDL_SCANCODE_CAPSLOCK: return "Caps";
    case SDL_SCANCODE_DELETE: return "Del";
    case SDL_SCANCODE_INSERT: return "Ins";
    case SDL_SCANCODE_PAGEUP: return "PgUp";
    case SDL_SCANCODE_PAGEDOWN: return "PgDn";
    case SDL_SCANCODE_SPACE: return "Space";
    default: break;
    }
    const char *n = sc > 0 && sc < SDL_SCANCODE_COUNT ? SDL_GetScancodeName((SDL_Scancode)sc) : "";
    if (!strncmp(n, "Keypad ", 7)) { snprintf(buf, sizeof buf, "Num%s", n + 7); return buf; }
    snprintf(buf, sizeof buf, "%s", n && *n ? n : "?");
    return buf;
}

// A keyboard binding (key or mouse button) as an icon
static void key_icon(Canvas *c, Box b, int sc) {
    if (sc > BIND_MOUSE && sc <= BIND_MOUSE_LAST) { mouse(c, b, sc - BIND_MOUSE, 0); return; }
    int dir;
    const char *l = key_short(sc, &dir);
    keycap(c, b, l, dir);
}

// Several keys (a stick's directions) on one keycap: arrows, or single-character labels side by side
static void keys_icon(Canvas *c, Box b, const int *slots, int dirs) {
    char label[16] = "";
    int arrows = 0, n = 0;
    bool letters = true;
    for (int i = 0; i < 4; i++) {
        if (!(dirs & (1 << i))) continue;
        int sc = g_bind_key[slots[i]], dir;
        if (sc > BIND_MOUSE && sc <= BIND_MOUSE_LAST) { letters = false; continue; }
        const char *l = key_short(sc, &dir);
        if (!l) arrows |= dir;
        else if (strlen(l) == 1 && n < 6) label[n++] = l[0];
        else letters = false;
    }
    if (arrows == dirs) { keycap(c, b, NULL, dirs); return; }
    if (letters && n && !arrows) {
        if (n == 4) {  // up left down right: "WASD"
            char wasd[5] = {label[0], label[2], label[1], label[3], 0};
            keycap(c, b, wasd, 0);
            return;
        }
        keycap(c, b, label, 0);
        return;
    }
    keycap(c, b, NULL, dirs);  // (a mix: show the directions)
}

// What the pointer does now, which some of the keyboard's icons follow. A sheet drawn on another thread is drawn for the
// moment it was asked for (t_pointer), whatever is opened or closed meanwhile.
typedef struct { bool set, preview, sensor, camera; } PointerIcons;
static _Thread_local PointerIcons t_pointer;
static PointerIcons pointer_icons(void) {
    if (t_pointer.set) return t_pointer;
    return (PointerIcons){true, pc_cursor_preview_active(), pc_cursor_sensor_active(), g_settings.mouse_camera != 0};
}

// Controls > Button icons: Keyboard always shows keys, and a controller's choice (Xbox, PlayStation...) always that
// controller's buttons, also while the keyboard and mouse are in use: a Steam Deck's trackpad camera reaches the game as
// a mouse, and its prompts went to keys though Steam Deck was chosen (#1770). Automatic: the device used last.
static int resolve_kind(void) {
    int k = g_settings.button_icons;
    if (k > ICONS_AUTO && k < ICONS_COUNT) return k;
    if (input_last_device() == DEVICE_KEYBOARD) return ICONS_KEYBOARD;
    int f = input_pad_family();
    return f == 1 ? ICONS_XBOX : f == 2 ? ICONS_PLAYSTATION : f == 3 ? ICONS_STEAMDECK : ICONS_NINTENDO;
}
int glyphs_icons(void) { return resolve_kind(); }

static int face_vertex(int host) {
    switch (host) {
    case SDL_GAMEPAD_BUTTON_EAST: return 0;
    case SDL_GAMEPAD_BUTTON_SOUTH: return 1;
    case SDL_GAMEPAD_BUTTON_NORTH: return 2;
    case SDL_GAMEPAD_BUTTON_WEST: return 3;
    default: return -1;
    }
}

int glyphs_pad_family(void) {
    switch (g_settings.button_icons) {
    case ICONS_XBOX: return 1;
    case ICONS_PLAYSTATION: return 2;
    case ICONS_STEAMDECK: return 3;
    case ICONS_NINTENDO: return 0;
    default: return bind_label_family();
    }
}

static void hud_positions_from_bindings(int pos[4]) {
    int p[4], mask = 0;
    for (int i = 0; i < 4; i++) {
        p[i] = face_vertex(g_bind_pad[BIND_A + i]);
        if (p[i] >= 0) mask |= 1 << p[i];
    }
    if (mask == 0xF && (p[0] != 0 || p[1] != 1 || p[2] != 2 || p[3] != 3)) {
        memcpy(pos, p, sizeof p);
        return;
    }
    static const int k_acts[4] = {0, 14, 2, 3};  // Interact (A), Cancel (B), Jump (X), Attack (Y)
    mask = 0;
    for (int i = 0; i < 4; i++) {
        p[i] = face_vertex(g_act_pad[k_acts[i]]);  // (the stored binding: ACT_FOLLOW is never stored any more)
        if (p[i] >= 0) mask |= 1 << p[i];
    }
    if (mask == 0xF) {
        memcpy(pos, p, sizeof p);
        return;
    }
    static const int k_nintendo[4] = {0, 1, 2, 3};
    memcpy(pos, k_nintendo, sizeof k_nintendo);
}

// A layout chosen by hand says where the buttons are on the controller in the hands, and its places stand as they are
// (Xbox: only for a pad with the Switch's letters, the others' places are known)
bool glyphs_hud_layout_drawn(void) {
    int layout = g_settings.button_layout;
    return layout > BUTTON_LAYOUT_AUTO && layout < BUTTON_LAYOUT_COUNT &&
           !(layout == BUTTON_LAYOUT_XBOX && glyphs_pad_family() != 0);
}

void glyphs_hud_positions(int pos[4]) {
    static const int k_presets[BUTTON_LAYOUT_COUNT][4] = {
        {0, 1, 2, 3},  // BUTTON_LAYOUT_AUTO (fallback: Nintendo)
        {0, 1, 2, 3},  // BUTTON_LAYOUT_NINTENDO: East A, South B, North X, West Y
        {1, 0, 2, 3},  // BUTTON_LAYOUT_SWAP_AB:  South A, East B, North X, West Y
        {1, 0, 3, 2},  // BUTTON_LAYOUT_XBOX:     South A, East B, West X, North Y
        {0, 1, 3, 2},  // BUTTON_LAYOUT_SWAP_XY:  East A, South B, West X, North Y
        {1, 3, 0, 2},  // BUTTON_LAYOUT_GAMECUBE: South A, West B, East X, North Y
    };
    if (glyphs_hud_layout_drawn()) memcpy(pos, k_presets[g_settings.button_layout], 4 * sizeof(int));
    else hud_positions_from_bindings(pos);
}

int glyphs_hud_corner(int host, const int pos[4]) {
    if (glyphs_hud_layout_drawn())
        for (int i = 0; i < 4; i++)
            if (g_bind_pad[BIND_A + i] == host) return pos[i];
    return face_vertex(host);
}

int glyphs_hud_letter_host(int i, const int pos[4]) {
    static const int k_host[4] = {SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_WEST};
    int own = g_bind_pad[BIND_A + i];
    return glyphs_hud_layout_drawn() || face_vertex(own) < 0 ? own : k_host[pos[i]];  // (on a shoulder: that letter stays)
}

static int g_hud_built[4];
static _Atomic bool g_hud_built_valid;  // (false: a mod's HUD, left as it is)
static uint64_t g_rune_btn;             // rune_slot's pane
RT_ON_RESET(glyphs_hud_built_reset) { g_hud_built_valid = false, g_rune_btn = 0; }  // (the next boot patches the layouts again)

void glyphs_hud_positions_built(const int pos[4]) {
    memcpy(g_hud_built, pos, sizeof g_hud_built);
    g_hud_built_valid = true;
}

bool glyphs_hud_positions_stale(void) {
    if (!g_hud_built_valid) return false;
    int pos[4];
    glyphs_hud_positions(pos);
    for (int i = 0; i < 4; i++)
        if ((pos[i] == 3) != (g_hud_built[i] == 3)) return true;
    return false;
}

// ---- the face buttons' characters follow the actions in play
// The game draws its prompts with the Switch buttons' characters (A B X Y). With per-action bindings an action can sit
// on another button than its Switch button's: in play each character stands for the button every action of its Switch
// button moved to (input_bind.h act_prompt_host: Jump and the other Switch X actions all on A, the X character shows
// A), while a rune is out the A character stands for Activate rune's button, and on the Master Cycle Zero A and B
// stand for Cycle accelerate's and Cycle brake's. The menus keep the Switch layer
// (g_bind_pad / g_bind_key): their prompts are the menus' own buttons. The sheet goes up again when that changes
// (generation), so a prompt on screen changes on the next frame.
#define ACT_ACTIVATE_RUNE 34   // (bindings.c k_act_names)
#define ACT_CYCLE_ACCELERATE 38
#define ACT_CYCLE_BRAKE 39
#define RUNE_ASKED_MS 150      // asked that recently: a rune is out
#define ACT_DISMOUNT 25
#define ACT_HORSE_SPEED 26
#define ACT_PET_HORSE 27
#define HORSE_ASKED_MS 1000    // asked that recently: Link is on a horse (its prompts take a moment to fade out)
#define FACE_SLOTS (BIND_ZR + 1)
static int g_face[2][FACE_SLOTS];  // latched by generation(): per device (pad, keys) the host for A, B, X, Y, the stick clicks, L, R, ZL, ZR

static bool in_play(void) { return g_site.pause_state && LD32(g_site.pause_state) == 0; }  // (not the pause menu, map)

// A rune is out: the game asks about Activate rune. Its prompt fades in before the first time it asks and out after the
// last, and while a rune is out it doesn't ask every frame: so the A prompt's label seen while it asked (any language)
// stands for the rune whenever it is on screen, fading in or out included, and is remembered for the next time a rune
// comes out (else the fade-in showed "A Activate" in the slot's own corner first). A time limit on top of that made the
// character and the slot flicker between the two while Magnesis was out.
// With no prompt on screen the last answer stays: the game redraws the button's texture and lays the slot out only
// while the prompt shows, so going back as it vanished left the next rune prompt's first frame in the old state ("Y
// Activate" in the slot's own corner). Another prompt (Take, Talk) is what puts it back.
// The ledge prompt with a binding of its own (Controls > Climb down a ledge) is one more case of the same: the A character
// and slot stand for that binding. They stay so for a moment after it has gone, for a prompt that comes and goes, but not
// in a conversation, whose windows show the A character too.
#define LEDGE_KEEP_MS 1000
static bool ledge_out(void) {
    static uint64_t seen;
    const uint64_t now = SDL_GetTicks();
    if (!act_climb_bound() || framepace_dialogue_ui()) return seen = 0, false;
    if (act_climb_prompt()) seen = now;
    else if (act_a_prompt_label() > 1) seen = 0;  // (another prompt)
    return seen && now - seen < LEDGE_KEEP_MS;
}
// (its second binding when it has no first; none on this device: ACT_NONE, and Interact answers the prompt there)
static int ledge_host(int dev) {
    const int h = act_bound(dev, ACT_CLIMB_DOWN, false);
    return h != ACT_NONE ? h : act_bound(dev, ACT_CLIMB_DOWN, true);
}
static int g_letter_swap = -1;  // the dim letter (B X Y: 1-3) in the slot's own corner while the slot is moved, or -1
static bool rune_out(void) {
    static uint32_t rune_label;
    static bool latched;
    uint32_t label = act_a_prompt_label();
    if (act_asked_within(ACT_ACTIVATE_RUNE, RUNE_ASKED_MS)) {
        if (label > 1) rune_label = label;
        return latched = true;
    }
    if (label > 1) latched = label == rune_label;
    return latched;
}

// While the A character stands for Activate rune, the A slot of the HUD's button diamond moves to that button's corner
// (and the dim letter there to the slot's own), with the values runtime/services/fs.c hud_letters_flyt gives a slot at
// boot. Not to the left corner, whose labels the game lays out the other way round.
static const float k_act_xy[4][2] = {{26.0f, 0.0f}, {0.0f, -26.0f}, {0.0f, 26.0f}, {-26.0f, 0.0f}};  // (fs.c)
static const float k_dim_xy[4][2] = {{26.2f, 0.8f}, {1.0f, -26.0f}, {0.8f, 26.0f}, {-25.5f, -0.2f}};
static void setf(uint64_t p, unsigned off, float v) { if (p) memcpy((void *)(uintptr_t)(p + off), &v, 4); }
static float getf(uint64_t p, unsigned off) {
    float v = 0;
    if (p) memcpy(&v, (const void *)(uintptr_t)(p + off), 4);
    return v;
}
static void hud_base_rot(bool has_al, int to, float *rz, float *sx) {
    if (has_al) {
        *rz = to == 1 ? -90.0f : to == 2 ? 90.0f : to == 3 ? 180.0f : 0.0f;
        *sx = 1.0f;
    } else {
        *rz = to == 0 ? 90.0f : to == 2 ? 180.0f : to == 3 ? -90.0f : 0.0f;
        *sx = to == 2 ? -1.0f : 1.0f;
    }
}

static int face_vertex(int host);
// PaDoCommandA_00's flashes (N_Attention_00's P_CaptureUse_00 to _02) hang from the layout, not from the button, so
// they go where the button goes (runtime/services/fs.c hud_letters_flyt places them the same way at boot, #1390). The
// other flashes are under their buttons and follow them.
static void a_flash_follow(int to) {
    static const char *const k_flash[3] = {"P_CaptureUse_00", "P_CaptureUse_01", "P_CaptureUse_02"};
    for (int i = 0; i < 3; i++) {
        uint64_t p = act_a_slot_pane(k_flash[i]);
        setf(p, 0x30, k_act_xy[to][0] + 60.0f), setf(p, 0x34, k_act_xy[to][1] + 4.0f);
    }
}
// The panes' new places show from the game's next layout pass, a frame after the glyph sheet's new character: the
// character waits for them (RUNE_SETTLE: 1.5 frames), or for one frame "Y Activate" showed in the slot's own corner.
// Where the slot is gets read back each time (the game can put it back by itself). Returns true once the slot has been
// where host's button is that long; *moved: the dim letter (1-3) that went to the slot's own corner, or -1.
static bool rune_slot(int host, int *moved) {  // host < 0: back to the slot's own corner
    static int applied = -1;
    static uint64_t applied_ns;
    int pos[4];
    glyphs_hud_positions(pos);
    *moved = -1;
    static int laid;  // the corner the slot had when its pane was found (3: another place)
    uint64_t btn = g_rune_btn;  // (looked up again only when the HUD was rebuilt)
    if (!btn || strncmp((const char *)(uintptr_t)(btn + 0xb8), "N_BtnA_00", 10)) {
        btn = g_rune_btn = act_a_slot_pane("N_BtnA_00");
        for (laid = 0; laid < 3 && (getf(btn, 0x30) != k_act_xy[laid][0] || getf(btn, 0x34) != k_act_xy[laid][1]);) laid++;
    }
    if (!btn) return true;
    if (!g_hud_built_valid) {  // (its A stays where the mod has it, and only a rune on another button than A moves)
        static const int k_nintendo[4] = {0, 1, 2, 3};
        if (laid == 0) memcpy(pos, k_nintendo, sizeof pos);
        else if (laid != pos[0]) return true;
        if (host == g_bind_pad[BIND_A]) host = -1;
    }
    int own = pos[0], to = host < 0 ? -1 : g_hud_built_valid ? glyphs_hud_corner(host, pos) : face_vertex(host);
    if (to < 0 || to == 3 || own == 3) to = own;
    for (int i = 1; i < 4 && to != own; i++)
        if (pos[i] == to) *moved = i;
    uint64_t now = SDL_GetTicksNS(), period = framepace_period_ns();
    uint64_t settle = (period ? period : 33333333ull) * 3 / 2;  // RUNE_SETTLE
    bool there = getf(btn, 0x30) == k_act_xy[to][0] && getf(btn, 0x34) == k_act_xy[to][1];
    if (there && to == applied) return to == own || now - applied_ns >= settle;
    if (there) { applied = to, applied_ns = now; return to == own; }
    uint64_t base = act_a_slot_pane("P_Base_00"), capture = act_a_slot_pane("N_CaptureA_00");
    float rz = 0.0f, sx = 1.0f;
    bool has_al = !g_hud_built_valid || g_hud_built[0] == 0 || g_hud_built[0] == 3;
    hud_base_rot(has_al, to, &rz, &sx);
    setf(btn, 0x30, k_act_xy[to][0]), setf(btn, 0x34, k_act_xy[to][1]);           // (translate)
    setf(base, 0x44, rz), setf(base, 0x48, sx);                                  // (rotate z, scale x)
    setf(capture, 0x30, k_act_xy[to][0] + (to == 3 ? -60.0f : 60.0f)), setf(capture, 0x34, k_act_xy[to][1]);
    a_flash_follow(to);
    static const char *const letters[4] = {0, "T_B_00", "T_X_00", "T_Y_00"};  // (B X Y: pos[1..3])
    for (int i = 1; i < 4; i++) {
        uint64_t t = act_a_slot_pane(letters[i]);
        int at = pos[i] == to ? own : pos[i];  // (the letter in the slot's new corner takes its old one)
        setf(t, 0x30, k_dim_xy[at][0]), setf(t, 0x34, k_dim_xy[at][1]);
    }
    applied = to, applied_ns = now;
    return to == own;
}

static void hud_diamond_sync(const int pos[4], bool a_rune_active) {
    if (!g_hud_built_valid || !in_play()) return;
    static const char *const k_btn[4] = {"N_BtnA_00", "N_BtnB_00", "N_BtnX_00", "N_BtnX_00"};
    static const char *const k_base[4] = {"P_Base_00", "P_BaseB_00", "P_BaseX_00", "P_BaseY_00"};
    static const char *const k_cap[4] = {"N_CaptureA_00", "N_CaptureB_00", "N_CaptureX_00", "N_CaptureY_00"};
    static const char *const k_dim[4][4] = {
        {NULL, "T_B_00", "T_X_00", "T_Y_00"},
        {"T_A_01", NULL, "T_X_00", "T_Y_00"},
        {"T_A_00", "T_B_00", NULL, "T_Y_00"},
        {"T_A_00", "T_B_00", "T_X_00", NULL},
    };
    for (int w = 0; w < 4; w++) {
        if (w == 0 && a_rune_active) continue;
        if ((g_hud_built[w] == 3) != (pos[w] == 3)) continue;
        int to = pos[w];
        bool built_al = g_hud_built[w] == 0 || g_hud_built[w] == 3;
        float rz = 0.0f, sx = 1.0f;
        hud_base_rot(built_al, to, &rz, &sx);
        uint64_t btn = act_hud_slot_pane(w, k_btn[w]);
        uint64_t base = act_hud_slot_pane(w, k_base[w]);
        uint64_t cap = act_hud_slot_pane(w, k_cap[w]);
        setf(btn, 0x30, k_act_xy[to][0]), setf(btn, 0x34, k_act_xy[to][1]);
        setf(base, 0x44, rz), setf(base, 0x48, sx);
        setf(cap, 0x30, k_act_xy[to][0] + (to == 3 ? -60.0f : 60.0f)), setf(cap, 0x34, k_act_xy[to][1]);
        if (w == 0) a_flash_follow(to);
        for (int i = 0; i < 4; i++) {
            if (!k_dim[w][i]) continue;
            uint64_t t = act_hud_slot_pane(w, k_dim[w][i]);
            setf(t, 0x30, k_dim_xy[pos[i]][0]), setf(t, 0x34, k_dim_xy[pos[i]][1]);
        }
    }
}

// Controls > Prompts follow action bindings (g_settings.prompts_follow); off: the Switch layer everywhere and the slot
// in its own corner (put back if the setting goes off with the slot moved). The ledge prompt shows its own binding either
// way: Interact's button, which the Switch layer would show, does nothing there.
static void resolve_face(void) {
    bool on = g_settings.prompts_follow, play = on && in_play(), ledge = in_play() && ledge_out(), rune = play && !ledge && rune_out();
    bool cycle = play && !rune && act_cycle_live();
    // On a horse A, B and L are Speed up horse, Dismount and Pet horse, unless A has a prompt of its own up (#1947)
    const bool horse = play && !rune && !cycle && act_asked_within(ACT_HORSE_SPEED, HORSE_ASKED_MS);
    const bool horse_a = horse && !act_a_prompt_label();
    // (a talk and a cutscene read the shoulder buttons and the stick clicks from the Switch layer)
    const bool shoulders = play && !framepace_dialogue_ui() && !framepace_in_event();
    const bool moving = rune || ledge;  // (also while the slot settles: the sync would put it back, and it never would)
    int a_host = rune ? act_effective(BIND_DEV_PAD, ACT_ACTIVATE_RUNE, NULL) : ledge ? ledge_host(BIND_DEV_PAD) : -1, moved = -1;
    if ((play || !on) && !rune_slot(a_host, &moved)) rune = ledge = false;  // (the characters follow once the slot is there)
    g_letter_swap = rune || ledge ? moved : -1;
    int pos[4];
    glyphs_hud_positions(pos);
    hud_diamond_sync(pos, moving);
    for (int dev = 0; dev < 2; dev++)
        for (int i = 0; i < FACE_SLOTS; i++) {
            int layer = dev ? g_bind_key[BIND_A + i] : g_bind_pad[BIND_A + i];
            int h = (i < 4 ? play : shoulders) ? act_prompt_host(dev ? BIND_DEV_KEY : BIND_DEV_PAD, BIND_A + i) : -1;
            if ((rune || ledge) && i == 0) {
                const int d = dev ? BIND_DEV_KEY : BIND_DEV_PAD;
                int r = rune ? act_effective(d, ACT_ACTIVATE_RUNE, NULL) : ledge_host(d);
                if (dev ? r > 0 : r >= 0) h = r;
            }
            if (cycle && i < 2) {  // (on the Master Cycle Zero its prompts are Accelerate and Brake: #967)
                int id = i == 0 ? ACT_CYCLE_ACCELERATE : ACT_CYCLE_BRAKE;
                int r = act_effective(dev ? BIND_DEV_KEY : BIND_DEV_PAD, id, NULL);  // (Cycle brake moves with the swap)
                if (dev ? r > 0 : r >= 0) h = r;
            }
            const int on_horse = !horse ? -1 : i == BIND_A && horse_a ? ACT_HORSE_SPEED : i == BIND_B ? ACT_DISMOUNT : i == BIND_L ? ACT_PET_HORSE : -1;
            if (on_horse >= 0) {
                int r = act_effective(dev ? BIND_DEV_KEY : BIND_DEV_PAD, on_horse, NULL);
                if (dev ? r > 0 : r >= 0) h = r;
            }
            g_face[dev][i] = h >= 0 && (dev ? h > 0 : 1) ? h : layer;
        }
    if (input_menu_ab_swapped()) {  // (the game's menus with A and B swapped: Select shows the button that selects)
        int a = g_face[0][0];
        g_face[0][0] = g_face[0][1], g_face[0][1] = a;
    }
}
// Pure Switch-layer face buttons for ImGui menu/quick-menu/map hint fonts (glyphs_font_generation):
// independent of in_play()/pause_state so opening or closing quick menus does not rebuild the ImGui font atlas.
static void fill_menu_face(int face[2][FACE_SLOTS]) {
    for (int i = 0; i < FACE_SLOTS; i++) {
        face[0][i] = g_bind_pad[BIND_A + i];
        face[1][i] = g_bind_key[BIND_A + i];
    }
}

// The Switch button whose controller button a dim letter shows: its own, or A's for the letter that took the slot's
// own corner while the slot is at the rune's (that corner is A's place on the controller)
static int letter_slot_of(int lswap, int b) { return lswap >= 0 && b == BIND_A + lswap ? BIND_A : b; }
static int letter_host(int b) {
    int pos[4];
    glyphs_hud_positions(pos);
    return glyphs_hud_letter_host(b - BIND_A, pos);
}
static int face_pad_of(const int face[2][FACE_SLOTS], int b) { return b >= BIND_A && b < FACE_SLOTS ? face[0][b - BIND_A] : g_bind_pad[b]; }
static int face_key_of(const int face[2][FACE_SLOTS], int b) { return b >= BIND_A && b < FACE_SLOTS ? face[1][b - BIND_A] : g_bind_key[b]; }

// in_game: true for the game's own NVN textures (follows action bindings in play + menu pointer state);
//          false for ImGui's menu/quick-menu/map hint fonts (stable Switch layer across pause transitions).
// *kind: the icons that number is of. The window's thread changes the device in use and the setting at any moment: asked
// again for the drawing, they could be others, and the wrong ones stayed in the caches under this number (#1969).
static uint32_t generation(bool in_game, int *kind) {
    const int k = *kind = resolve_kind();
    uint32_t h = (2166136261u ^ (uint32_t)k) * 16777619u;  // (its own step: beside the layout, two pairs of both had one number)
    h = (h ^ (uint32_t)g_settings.button_layout) * 16777619u;
    if (in_game) {
        resolve_face();
        for (int d = 0; d < 2; d++)
            for (int i = 0; i < FACE_SLOTS; i++) h = (h ^ (uint16_t)g_face[d][i]) * 16777619u;
        h = (h ^ (uint32_t)(g_letter_swap + 1)) * 16777619u;
        int pos[4];
        glyphs_hud_positions(pos);  // (the dim letters)
        h = (h ^ (uint32_t)(pos[0] | pos[1] << 2 | pos[2] << 4 | pos[3] << 6)) * 16777619u;
    }
    if (k == ICONS_KEYBOARD) {
        if (in_game) {
            h = (h ^ pc_cursor_preview_active()) * 16777619u;
            h = (h ^ pc_cursor_sensor_active()) * 16777619u;
        }
        for (int i = 0; i < BIND_KEY_COUNT; i++) h = (h ^ (uint16_t)g_bind_key[i]) * 16777619u;
        h = (h ^ g_settings.mouse_camera) * 16777619u;
    } else {
        for (int i = 0; i < BIND_PAD_COUNT; i++) h = (h ^ (uint16_t)g_bind_pad[i]) * 16777619u;
    }
    return h | 1;
}

uint32_t glyphs_generation(void) { int kind; return generation(true, &kind); }
uint32_t glyphs_font_generation(void) { int kind; return generation(false, &kind); }

// The PlayStation drawing: the DualShock 4 for one of them, else the DualSense
static int playstation_drawn(void) {
    SDL_JoystickID id = bind_pad_current();
    return id && SDL_GetGamepadTypeForID(id) == SDL_GAMEPAD_TYPE_PS4 ? HW_DEVICE_PS4 : HW_DEVICE_PS5;
}
static int glyphs_console_wanted(void) {
    switch (g_settings.button_icons) {
    case ICONS_STEAMDECK: return HW_DEVICE_DECK;
    case ICONS_XBOX: return HW_DEVICE_XBOX;
    case ICONS_PLAYSTATION: return playstation_drawn();
    case ICONS_AUTO: {  // the controller in use (an Xbox or PlayStation one also on a Deck), else the Deck's own
        int f = bind_label_family();  // (the controller connected, also before the game opens one)
        if (f == 1 || f == 2) return f == 1 ? HW_DEVICE_XBOX : playstation_drawn();
        return f == 3 || settings_steam_deck() ? HW_DEVICE_DECK : -1;
    }
    default: return -1;  // (keyboard, Nintendo: the game's Switch)
    }
}

static volatile int g_console = -2;  // (-2: not decided this boot)
RT_ON_RESET(glyphs_console_reset) { g_console = -2; }  // (a restart decides again)

int glyphs_console(void) {
    if (g_console == -2) {
        g_console = glyphs_console_wanted();
        static const char *const names[HW_DEVICE_COUNT] = {"the Steam Deck", "an Xbox controller", "a DualSense",
                                                          "a DualShock 4"};
        LOG("[glyphs] Controls page: %s\n", g_console >= 0 ? names[g_console] : "the game's Switch");
    }
    return g_console;
}
bool glyphs_console_stale(void) { return g_console != -2 && g_console != glyphs_console_wanted(); }

static const char *const k_kind_names[ICONS_COUNT] = {"auto", "keyboard", "Xbox", "PlayStation", "Nintendo", "Steam Deck"};

// The icon for one glyph: false = keep the game's (or *copy: the game's glyph for that code instead)
static bool draw_glyph(Canvas *c, Box b, int code, int kind, bool pack, int *copy,
                       const int face[2][FACE_SLOTS], int lswap, bool in_game) {
    Meaning m = meaning(code);
    *copy = 0;
    if (m.kind == G_KEEP) return false;
    int fam = kind == ICONS_PLAYSTATION ? 2 : kind == ICONS_STEAMDECK ? 3 : 1;
    if (pack && kind != ICONS_KEYBOARD) {  // a pack's own icons, following the controller bindings
        int host = -1;
        if (m.kind == G_BUTTON) host = face_pad_of(face, m.arg);
        else if (m.kind == G_DPAD && !(m.arg & (m.arg - 1))) host = g_bind_pad[k_dpad_slot[dir_index(m.arg)]];
        int want = host >= 0 ? pack_code(host) : 0;
        if (want && want != code) *copy = want;
        return false;
    }
    if (kind == ICONS_NINTENDO) {  // the game's glyphs, following the controller bindings
        int host = -1;
        if (m.kind == G_BUTTON) host = face_pad_of(face, m.arg);
        else if (m.kind == G_LETTER) host = letter_host(letter_slot_of(lswap, m.arg));
        else if (m.kind == G_DPAD && !(m.arg & (m.arg - 1))) host = g_bind_pad[k_dpad_slot[dir_index(m.arg)]];
        int want = host >= 0 ? nintendo_code(host) : 0;
        if (want && want != code) *copy = want;
        return false;
    }
    if (kind == ICONS_KEYBOARD) {
        switch (m.kind) {
        case G_BUTTON:
            if (in_game && m.arg == BIND_RSTICK && pointer_icons().preview) { mouse(c, b, SDL_BUTTON_LEFT, 0); return true; }
            key_icon(c, b, (in_game && m.arg == BIND_Y && pointer_icons().sensor) ? g_bind_key[BIND_LEFT] : face_key_of(face, m.arg)); return true;
        case G_LETTER: key_icon(c, b, g_bind_key[letter_slot_of(lswap, m.arg)]); return true;
        case G_DPAD:
            if (!(m.arg & (m.arg - 1))) key_icon(c, b, g_bind_key[k_dpad_slot[dir_index(m.arg)]]);
            else keys_icon(c, b, k_dpad_slot, m.arg);
            return true;
        case G_LSTICK: {
            static const int ls[4] = {BIND_LS_UP, BIND_LS_DOWN, BIND_LS_LEFT, BIND_LS_RIGHT};
            if (!(m.arg & (m.arg - 1))) key_icon(c, b, g_bind_key[ls[dir_index(m.arg)]]);
            else keys_icon(c, b, ls, m.arg);
            return true;
        }
        default: {  // the right stick: the mouse when it turns the camera, else its keys
            if (in_game && pointer_icons().preview) { mouse(c, b, SDL_BUTTON_LEFT, 0); return true; }
            static const int rs[4] = {BIND_RS_UP, BIND_RS_DOWN, BIND_RS_LEFT, BIND_RS_RIGHT};
            if (pointer_icons().camera) mouse(c, b, 0, m.arg);
            else if (!(m.arg & (m.arg - 1))) key_icon(c, b, g_bind_key[rs[dir_index(m.arg)]]);
            else keys_icon(c, b, rs, m.arg);
            return true;
        }
        }
    }
    // Xbox / PlayStation / Steam Deck: buttons through the bindings; the sticks keep the game's (L / R)
    switch (m.kind) {
    case G_BUTTON: pad_button(c, b, face_pad_of(face, m.arg), fam); return true;
    case G_LETTER: pad_button(c, b, letter_host(letter_slot_of(lswap, m.arg)), fam); return true;
    case G_DPAD:
        if (!(m.arg & (m.arg - 1))) {
            int host = g_bind_pad[k_dpad_slot[dir_index(m.arg)]];
            if (host != k_dpad_host[dir_index(m.arg)]) { pad_button(c, b, host, fam); return true; }
        }
        (fam == 2 ? dpad_ps : dpad)(c, b, m.arg);
        return true;
    default: return false;
    }
}

// Where glyph index i's cell is in the uploaded sheet: its top-left pixel (rows run bottom-up: sheet_y). The one-texel
// gutter comes before each cell, on its left and above it (as text_redraw.c's cell_origin): taken as after it, a redrawn
// cell kept the game's last row and column. U+E090 and U+E091, the dim A and B of the HUD's diamond, are grey blocks in
// the game's sheet, and their last row showed as a line under the button (#1598).
static void cell_origin(const SheetFont *f, uint32_t i, int *x0, int *y0) {
    *x0 = (int)(i % f->cols) * (int)(f->cw + 1) + 1;
    *y0 = (int)(i / f->cols) * (int)(f->ch + 1) + 1;
}
// The row of a cell's pixel y (y down) in the sheet as stored (bottom-up), k pixels for each of the game's texels
static int sheet_y(const SheetFont *f, uint32_t k, int y0, int y) { return (int)(f->sheet_h * k) - 1 - (y0 * (int)k + y); }

// The sheet as already redrawn, one per generation and size. Opening or closing a menu with the keyboard changes the
// generation (the pointer's state above) and each redraw took 50-60 ms of a frame (#591). The sheet's contents are
// checked first and the icons depend only on the generation, so a sheet of the same generation is the same.
#define SHEET_CACHE 8
static struct { uint32_t gen, k; uint64_t bytes; uint8_t *data; } g_sheet_cache[SHEET_CACHE];
static int g_sheet_next;
static pthread_mutex_t g_sheet_lock = PTHREAD_MUTEX_INITIALIZER;

static bool sheet_cached(uint32_t gen, uint32_t k, uint8_t *out, uint64_t bytes) {
    bool found = false;
    pthread_mutex_lock(&g_sheet_lock);
    for (int i = 0; i < SHEET_CACHE && !found; i++)
        if (g_sheet_cache[i].data && g_sheet_cache[i].gen == gen && g_sheet_cache[i].k == k && g_sheet_cache[i].bytes == bytes)
            memcpy(out, g_sheet_cache[i].data, bytes), found = true;
    pthread_mutex_unlock(&g_sheet_lock);
    return found;
}

static void sheet_cache_add(uint32_t gen, uint32_t k, const uint8_t *data, uint64_t bytes) {
    pthread_mutex_lock(&g_sheet_lock);
    typeof(g_sheet_cache[0]) *e = &g_sheet_cache[g_sheet_next];
    if (e->bytes != bytes) free(e->data), e->data = malloc(bytes), e->bytes = bytes;
    if (e->data) {
        memcpy(e->data, data, bytes);
        e->gen = gen, e->k = k;
        g_sheet_next = (g_sheet_next + 1) % SHEET_CACHE;
    } else {
        e->bytes = 0;
    }
    pthread_mutex_unlock(&g_sheet_lock);
}

// The texture at addr is the game's glyph sheet (its size, format and contents)
// (or a button pack's: g_packs); NULL when it is not
static const SheetFont *sheet_of(uint64_t addr, uint64_t pool_lo, uint64_t pool_hi, uint32_t format, uint32_t w, uint32_t h) {
    bool tried = false;
    uint64_t hash = 0;
    for (int i = -1; i < g_npacks; i++) {
        const SheetFont *f = i < 0 ? &k_sheet : &g_packs[i];
        if (format != f->fmt || w != f->sheet_w || h != f->sheet_h || addr < pool_lo || addr + f->bytes > pool_hi) continue;
        hash = fnv1a((const uint8_t *)(uintptr_t)addr, f->bytes);
        tried = true;
        bool ok = f == &k_sheet && hash == SHEET_HASH;
        for (int j = 0; j < f->nhash; j++) ok |= hash == f->hash[j];
        if (ok) return f;
    }
    if (tried) {
        static int nlog;
        if (nlog++ < 4) LOG("[glyphs] %ux%u texture %llx (format %x) is not a button glyph sheet (hash %016llx)\n", w, h,
                            (unsigned long long)addr, format, (unsigned long long)hash);
    }
    return NULL;
}

// The icons for the device in use, into img: the sheet as stored, k pixels for each of the game's texels. orig: the
// game's sheet; base: the same at img's size (orig itself at 1x), for the glyphs kept or moved. Returns how many changed.
// rgb (a BC3 pack's colour, 3 bytes a pixel, at 1x; NULL for BC4): moved with the cells, white where drawn.
// A cell goes with its gutter (on its left and above it): the enlarged sheet's edges reach into it (glyphs_draw_sheet
// keeps them out of the others'), and the grey blocks' showed as a faint box around the dim A and B (#1598).
static int redraw_sheet(const SheetFont *f, const uint8_t *orig, const uint8_t *base, uint32_t k, int kind, uint8_t *img,
                        const uint8_t *rgb_base, uint8_t *rgb, const int face[2][FACE_SLOTS], int lswap, bool in_game) {
    uint32_t w = f->sheet_w, h = f->sheet_h, W = w * k, n = CELL * k, cw = f->cw, ch = f->ch, nw = cw * k, nh = ch * k;
    memcpy(img, base, (uint64_t)W * h * k);
    if (rgb) memcpy(rgb, rgb_base, (uint64_t)w * h * 3);
    Canvas cv;
    if (!canvas_init(&cv, (int)k)) return 0;
    int changed = 0;
    for (int code = 0xE040; code < 0xE0A0; code++) {
        uint32_t gi = font_index(f, code);
        if (gi == 0xffff || gi >= f->cols * f->rows) continue;
        int x0, y0, lx0, ly0;
        cell_origin(f, gi, &x0, &y0);
        if (x0 + (int)cw > (int)w || y0 + (int)ch > (int)h) continue;
        Meaning mc = meaning(code);  // (a diamond letter: the box of the letter it stands for)
        uint32_t li = mc.kind == G_LETTER ? font_index(f, 0xE040 + mc.arg - BIND_A) : gi;
        cell_origin(f, li < f->cols * f->rows ? li : gi, &lx0, &ly0);
        // the original glyph's box (its lit pixels)
        int bx0 = (int)cw, by0 = (int)ch, bx1 = -1, by1 = -1;
        for (int y = 0; y < (int)ch; y++)
            for (int x = 0; x < (int)cw; x++)
                if (orig[(uint64_t)sheet_y(f, 1, ly0, y) * w + lx0 + x] > 96) {  // (a diamond letter: its letter's box)
                    if (x < bx0) bx0 = x;
                    if (x > bx1) bx1 = x;
                    if (y < by0) by0 = y;
                    if (y > by1) by1 = y;
                }
        if (bx1 < 0) bx0 = (int)cw * 4 / 50, by0 = (int)ch * 6 / 50, bx1 = (int)cw * 45 / 50, by1 = (int)ch * 45 / 50;
        Box b = {(bx0 + bx1 + 1) / 2.0f, (by0 + by1 + 1) / 2.0f, (float)(by1 - by0 + 1), (float)(bx1 - bx0 + 1)};
        memset(cv.a, 0, (size_t)n * n * sizeof *cv.a);
        int copy = 0;
        bool drawn = draw_glyph(&cv, b, code, kind, f->pack, &copy, face, lswap, in_game);
        uint32_t ci = copy ? font_index(f, copy) : 0xffff;
        if (ci != 0xffff && ci < f->cols * f->rows) {  // the game's (or the pack's) glyph from another cell
            int sx0, sy0;
            cell_origin(f, ci, &sx0, &sy0);
            for (int y = -(int)k; y < (int)nh; y++)
                memcpy(img + (uint64_t)sheet_y(f, k, y0, y) * W + (x0 - 1) * k, base + (uint64_t)sheet_y(f, k, sy0, y) * W + (sx0 - 1) * k, nw + k);
            for (uint32_t y = 0; rgb && y < ch; y++)
                memcpy(rgb + ((uint64_t)sheet_y(f, 1, y0, (int)y) * w + x0) * 3, rgb_base + ((uint64_t)sheet_y(f, 1, sy0, (int)y) * w + sx0) * 3, cw * 3);
            changed++;
        } else if (drawn) {
            for (int y = -(int)k; y < 0; y++) memset(img + (uint64_t)sheet_y(f, k, y0, y) * W + (x0 - 1) * k, 0, nw + k);
            for (uint32_t y = 0; y < nh; y++) memset(img + (uint64_t)sheet_y(f, k, y0, (int)y) * W + (x0 - 1) * k, 0, k);
            for (uint32_t y = 0; y < nh; y++)
                for (uint32_t x = 0; x < nw; x++)
                    img[(uint64_t)sheet_y(f, k, y0, (int)y) * W + x0 * k + x] = (uint8_t)lroundf(cv.a[y * n + x] * 255);
            for (uint32_t y = 0; rgb && y < ch; y++) memset(rgb + ((uint64_t)sheet_y(f, 1, y0, (int)y) * w + x0) * 3, 255, cw * 3);
            changed++;
        }
    }
    canvas_free(&cv);
    return changed;
}

// SAVAGEWIND_GLYPH_DUMP: the sheet as uploaded (as stored: bottom-up), the original before it when one is given
static void dump_sheet(const uint8_t *orig, const uint8_t *img, uint32_t w, uint32_t h) {
    static int n;
    char path[128];
    snprintf(path, sizeof path, "build/glyph_sheet_%d.pgm", ++n);
    FILE *fp = n <= 16 ? fopen(path, "wb") : NULL;
    if (!fp) return;
    fprintf(fp, "P5\n%u %u\n255\n", orig ? w * 2 : w, h);
    for (uint32_t y = 0; y < h; y++) {
        if (orig) fwrite(orig + (uint64_t)y * w, 1, w, fp);
        fwrite(img + (uint64_t)y * w, 1, w, fp);
    }
    fclose(fp);
}

bool glyphs_apply(uint64_t addr, uint64_t pool_lo, uint64_t pool_hi, uint32_t format, uint32_t w, uint32_t h,
                  uint8_t *lin, uint32_t wb, uint32_t hb) {
    const SheetFont *f = w == wb * 4 && h == hb * 4 ? sheet_of(addr, pool_lo, pool_hi, format, w, h) : NULL;
    if (!f) return false;
    bool menu_sheet = addr < GUEST_LO || addr >= GUEST_HI;
    int kind;
    uint32_t gen = generation(!menu_sheet, &kind) ^ (menu_sheet ? 0x3c3c0000u : 0) ^ (f->pack ? 0x5a5a0000u : 0);
    bool dump = getenv("SAVAGEWIND_GLYPH_DUMP") != NULL;
    if (!dump && sheet_cached(gen, 1, lin, f->bytes)) return true;
    int face[2][FACE_SLOTS], lswap = -1;
    if (menu_sheet) fill_menu_face(face);
    else memcpy(face, g_face, sizeof face), lswap = g_letter_swap;
    bool bc3 = f->fmt != FMT_BC4;
    uint32_t bpb = bc3 ? 16 : 8;
    uint8_t *orig = malloc((uint64_t)w * h), *img = malloc((uint64_t)w * h);
    uint8_t *rgb0 = bc3 ? malloc((uint64_t)w * h * 3) : NULL, *rgb = bc3 ? malloc((uint64_t)w * h * 3) : NULL;
    if (!orig || !img || (bc3 && (!rgb0 || !rgb))) { free(orig), free(img), free(rgb0), free(rgb); return true; }
    bc4_decode(lin, wb, hb, orig, bpb);
    if (bc3) bc1_decode(lin, wb, hb, rgb0);
    int changed = redraw_sheet(f, orig, orig, 1, kind, img, rgb0, rgb, face, lswap, !menu_sheet);
    if (changed) bc4_encode(img, wb, hb, lin, bpb);
    if (changed && bc3) bc1_encode(rgb, wb, hb, lin);
    free(rgb0), free(rgb);
    sheet_cache_add(gen, 1, lin, f->bytes);
    static int nlog;
    if (nlog++ < 16)
        LOG("[glyphs] button glyph sheet %llx%s: %s icons, %d glyphs redrawn\n", (unsigned long long)addr,
            f->pack ? " (button pack)" : "", k_kind_names[kind], changed);
    if (dump) dump_sheet(orig, img, w, h);
    free(orig);
    free(img);
    return true;
}

bool glyphs_sheet_known(uint64_t addr, uint64_t pool_lo, uint64_t pool_hi, uint32_t format, uint32_t w, uint32_t h) {
    return sheet_of(addr, pool_lo, pool_hi, format, w, h) != NULL;
}

// Gameplay > Sharper text. The icons are shapes and Fira Sans, so they are drawn again at the larger size rather
// than enlarged; the game's own glyphs (the ones kept, and all of them with the Nintendo icons) are enlarged as the
// game's text is (text_upscale.c), once a boot: the sheet's contents never change.
// At 4x that is 11 to 30 ms, so textures.c has it done by a thread (#1967): the job has all it is drawn from that changes
// during play, taken on the render thread together with its key.
struct GlyphSheetJob {
    const SheetFont *f;
    uint32_t gen, w, h, wb, hb;
    int face[2][FACE_SLOTS], lswap, kind;
    bool menu_sheet;
    PointerIcons pointer;
    uint8_t lin[];
};
static uint8_t *g_big;  // (g_big_lock)
static uint32_t g_big_k;
static const SheetFont *g_big_f;
static pthread_mutex_t g_big_lock = PTHREAD_MUTEX_INITIALIZER;

GlyphSheetJob *glyphs_sheet_job(uint64_t addr, uint64_t pool_lo, uint64_t pool_hi, uint32_t format, uint32_t w, uint32_t h,
                                const uint8_t *lin, uint32_t wb, uint32_t hb, uint64_t *key) {
    if (w != wb * 4 || h != hb * 4) return NULL;
    const SheetFont *f = sheet_of(addr, pool_lo, pool_hi, format, w, h);
    if (!f || f->fmt != FMT_BC4) return NULL;  // (BC4 only: a BC3 sheet keeps the game's size, textures.c)
    GlyphSheetJob *j = malloc(sizeof *j + (uint64_t)wb * hb * 8);
    if (!j) return NULL;
    *j = (GlyphSheetJob){.f = f, .w = w, .h = h, .wb = wb, .hb = hb, .lswap = -1, .menu_sheet = addr < GUEST_LO || addr >= GUEST_HI};
    j->gen = generation(!j->menu_sheet, &j->kind) ^ (j->menu_sheet ? 0x3c3c0000u : 0) ^ (f->pack ? 0x5a5a0000u : 0);
    if (j->menu_sheet) fill_menu_face(j->face);
    else memcpy(j->face, g_face, sizeof j->face), j->lswap = g_letter_swap;
    j->pointer = pointer_icons();
    memcpy(j->lin, lin, (uint64_t)wb * hb * 8);
    *key = ((uint64_t)j->gen << 32 | (uint32_t)(f == &k_sheet ? 0 : f - g_packs + 1)) * 0x9E3779B97F4A7C15ull | 1;
    return j;
}

void glyphs_sheet_draw(const GlyphSheetJob *j, uint32_t k, uint8_t *out) {
    const SheetFont *f = j->f;
    const uint32_t w = j->w, h = j->h;
    uint64_t bytes = (uint64_t)w * k * h * k;
    bool dump = getenv("SAVAGEWIND_GLYPH_DUMP") != NULL;
    if (!dump && sheet_cached(j->gen, k, out, bytes)) return;
    uint8_t *orig = malloc((uint64_t)w * h);
    if (!orig) { memset(out, 0, bytes); return; }
    uint64_t t0 = SDL_GetTicksNS();
    bc4_decode(j->lin, j->wb, j->hb, orig, 8);
    const uint8_t *base = orig;
    if (k > 1) {
        pthread_mutex_lock(&g_big_lock);
        if (g_big_k != k || g_big_f != f) {
            free(g_big);
            g_big = malloc(bytes);
            g_big_k = g_big && text_upscale(orig, w, h, k, true, f->cw, f->ch, g_big) ? k : 0;
            g_big_f = f;
        }
        base = g_big_k == k ? g_big : NULL;
    }
    int changed = 0;
    t_pointer = j->pointer;
    if (base) changed = redraw_sheet(f, orig, base, k, j->kind, out, NULL, NULL, j->face, j->lswap, !j->menu_sheet);
    else memset(out, 0, bytes);
    t_pointer.set = false;
    if (k > 1) pthread_mutex_unlock(&g_big_lock);
    if (base) sheet_cache_add(j->gen, k, out, bytes);
    static _Atomic int nlog;
    if (atomic_fetch_add(&nlog, 1) < 16)
        LOG("[glyphs] button glyph sheet drawn %ux: %s icons, %d glyphs redrawn in %.1f ms\n", k, k_kind_names[j->kind], changed,
            (SDL_GetTicksNS() - t0) / 1e6);
    if (dump) dump_sheet(NULL, out, w * k, h * k);
    free(orig);
}

bool glyphs_draw_sheet(uint64_t addr, uint64_t pool_lo, uint64_t pool_hi, uint32_t format, uint32_t w, uint32_t h,
                       const uint8_t *lin, uint32_t wb, uint32_t hb, uint32_t k, uint8_t *out) {
    if (k < 2 || k > 4 || w != wb * 4 || h != hb * 4) return false;
    uint64_t key;
    GlyphSheetJob *j = glyphs_sheet_job(addr, pool_lo, pool_hi, format, w, h, lin, wb, hb, &key);
    if (j) {
        glyphs_sheet_draw(j, k, out);
        free(j);
        return true;
    }
    uint8_t *orig = malloc((uint64_t)w * h);  // (something else in its memory now: only enlarged)
    if (!orig) return false;
    bc4_decode(lin, wb, hb, orig, 8);
    if (!text_upscale(orig, w, h, k, false, 0, 0, out)) memset(out, 0, (uint64_t)w * k * h * k);
    free(orig);
    return false;
}

// Some prompts are not text: the HUD draws them with textures of its own layouts (Layout/Common.sblarc): the action
// button ("Pick up", "Talk"...), the paraglider's button with its diamond of the others, the d-pad of the quick menus.
// R8 coverage masks, a button glyph each, recognised by size and contents (as uploaded, deswizzled). The dim letters
// of that diamond are text: runtime/services/fs.c (hud_letters_patch) makes them icon characters of this sheet.
typedef struct { uint16_t w, h; uint64_t hash; int code; } LayoutIcon;
static const LayoutIcon k_layout_icons[] = {
    {48, 48, 0x3cf281fb77fe6e1full, 0xE040},  // Nt_KeyTexA_00
    {48, 48, 0x5c11641d8572ef3eull, 0xE041},  // Nt_KeyTexB_00
    {48, 48, 0x80ac73dec7998dc2ull, 0xE042},  // Nt_KeyTexX_00
    {48, 48, 0x4d2a26b5991ee454ull, 0xE043},  // Nt_KeyTexY_00
    {48, 48, 0x01ba4a1c31788ef6ull, 0xE044},  // Nt_KeyTexL_00
    {48, 48, 0xc85329ba2d18b0cbull, 0xE046},  // Nt_KeyTexZL_00
    {48, 48, 0xc3719621a38a3959ull, 0xE05E},  // Nt_KeyTexLSt_01: the left stick
    {48, 48, 0x0d90f7505ab43e59ull, 0xE052},  // Nt_KeyTexLSt_00: the left stick, up
    {46, 46, 0xde6c79012595283cull, 0xE049},  // ButtonIcon46_00: the d-pad
    {64, 64, 0xc171fee97aa2e0b1ull, 0xE049},  // ButtonIconL46NN_00: the d-pad (the shortcuts at the top left)
};

static const LayoutIcon *find_layout_icon(uint32_t w, uint32_t h, const uint8_t *lin, uint32_t row) {
    if (w > 2 * CELL || h > 2 * CELL || row < w) return NULL;
    const LayoutIcon *li = NULL;
    for (size_t i = 0; i < sizeof k_layout_icons / sizeof *k_layout_icons && !li; i++)
        if (k_layout_icons[i].w == w && k_layout_icons[i].h == h) {
            uint64_t hash = 0xcbf29ce484222325ull;
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++) hash = (hash ^ lin[(uint64_t)y * row + x]) * 0x100000001b3ull;
            for (size_t k = i; k < sizeof k_layout_icons / sizeof *k_layout_icons; k++)
                if (k_layout_icons[k].w == w && k_layout_icons[k].h == h && k_layout_icons[k].hash == hash) li = &k_layout_icons[k];
            break;
        }
    return li;
}

bool glyphs_is_layout_icon(uint32_t w, uint32_t h, const uint8_t *lin, uint32_t row) {
    return find_layout_icon(w, h, lin, row) != NULL;
}

#define LAYOUT_CACHE 32
static struct { uint32_t gen, w, h, s; int code; uint64_t bytes; uint8_t *data; } g_layout_cache[LAYOUT_CACHE];
static int g_layout_next;
static pthread_mutex_t g_layout_lock = PTHREAD_MUTEX_INITIALIZER;

static bool layout_code_uses_face(int code) { return code >= 0xE040 && code <= 0xE043; }

static bool layout_cached(uint32_t gen, int code, uint32_t w, uint32_t h, uint32_t s, uint8_t *out, uint32_t out_row) {
    uint64_t row_bytes = (uint64_t)w * s, rows = (uint64_t)h * s, bytes = row_bytes * rows;
    bool found = false;
    pthread_mutex_lock(&g_layout_lock);
    for (int i = 0; i < LAYOUT_CACHE && !found; i++)
        if (g_layout_cache[i].data && g_layout_cache[i].gen == gen && g_layout_cache[i].code == code &&
            g_layout_cache[i].w == w && g_layout_cache[i].h == h && g_layout_cache[i].s == s &&
            g_layout_cache[i].bytes == bytes) {
            if (out_row == row_bytes) memcpy(out, g_layout_cache[i].data, bytes);
            else for (uint64_t y = 0; y < rows; y++) memcpy(out + y * out_row, g_layout_cache[i].data + y * row_bytes, row_bytes);
            found = true;
        }
    pthread_mutex_unlock(&g_layout_lock);
    return found;
}

static void layout_cache_add(uint32_t gen, int code, uint32_t w, uint32_t h, uint32_t s, const uint8_t *src, uint32_t src_row) {
    uint64_t row_bytes = (uint64_t)w * s, rows = (uint64_t)h * s, bytes = row_bytes * rows;
    pthread_mutex_lock(&g_layout_lock);
    typeof(g_layout_cache[0]) *e = &g_layout_cache[g_layout_next];
    if (e->bytes != bytes) free(e->data), e->data = malloc(bytes), e->bytes = bytes;
    if (e->data) {
        if (src_row == row_bytes) memcpy(e->data, src, bytes);
        else for (uint64_t y = 0; y < rows; y++) memcpy(e->data + y * row_bytes, src + y * src_row, row_bytes);
        e->gen = gen, e->code = code, e->w = w, e->h = h, e->s = s;
        g_layout_next = (g_layout_next + 1) % LAYOUT_CACHE;
    } else {
        e->bytes = 0;
    }
    pthread_mutex_unlock(&g_layout_lock);
}

// The icon li for the device in use into out, s texels for each of the texture's (rows out_row apart; out may be lin
// at s = 1). False when the game's own stays (lin unchanged at s = 1).
static bool layout_draw(const LayoutIcon *li, uint32_t w, uint32_t h, const uint8_t *lin, uint32_t row, uint32_t s,
                        uint8_t *out, uint32_t out_row, int kind, const int face[2][FACE_SLOTS], int lswap, bool in_game) {
    // the icon's box (its lit pixels), in a cell canvas with the texture centred in it (scaled down to fit)
    float k = w > CELL || h > CELL ? (float)CELL / (float)(w > h ? w : h) : 1;
    float ox = (CELL - w * k) / 2, oy = (CELL - h * k) / 2;
    int bx0 = (int)w, by0 = (int)h, bx1 = -1, by1 = -1;
    for (int y = 0; y < (int)h; y++)
        for (int x = 0; x < (int)w; x++)
            if (lin[(uint64_t)y * row + x] > 96) {
                if (x < bx0) bx0 = x;
                if (x > bx1) bx1 = x;
                if (y < by0) by0 = y;
                if (y > by1) by1 = y;
            }
    if (bx1 < 0) return false;
    Box b = {ox + (bx0 + bx1 + 1) * k / 2, oy + (by0 + by1 + 1) * k / 2, (by1 - by0 + 1) * k, (bx1 - bx0 + 1) * k};
    Canvas cv;
    if (!canvas_init(&cv, (int)s)) return false;
    int copy = 0;
    bool drawn = draw_glyph(&cv, b, li->code, kind, false, &copy, face, lswap, in_game);  // (Nintendo: the game's own, even with other bindings)
    if (!drawn && kind == ICONS_NINTENDO && copy) {
        if (copy >= 0xE040 && copy <= 0xE043) {
            static const char *const k_nin_face[4] = {"A", "B", "X", "Y"};
            round_label(&cv, b, k_nin_face[copy - 0xE040]);
            drawn = true;
        } else if (copy >= 0xE044 && copy <= 0xE047) {
            static const char *const k_nin_sh[4] = {"L", "R", "ZL", "ZR"};
            tab_label(&cv, b, k_nin_sh[copy - 0xE044]);
            drawn = true;
        }
    }
    if (drawn)
        for (uint32_t y = 0; y < h * s; y++)
            for (uint32_t x = 0; x < w * s; x++) {  // (bilinear from the canvas; at 48x48 the canvas's own pixels)
                float fx = clampf((ox + (x + 0.5f) / s * k) * s - 0.5f, 0, cv.n - 1), fy = clampf((oy + (y + 0.5f) / s * k) * s - 0.5f, 0, cv.n - 1);
                int x0 = (int)fx, y0 = (int)fy, x1 = x0 + 1 < cv.n ? x0 + 1 : x0, y1 = y0 + 1 < cv.n ? y0 + 1 : y0;
                float tx = fx - x0, ty = fy - y0;
                float a = (cv.a[y0 * cv.n + x0] * (1 - tx) + cv.a[y0 * cv.n + x1] * tx) * (1 - ty) +
                          (cv.a[y1 * cv.n + x0] * (1 - tx) + cv.a[y1 * cv.n + x1] * tx) * ty;
                out[(uint64_t)y * out_row + x] = (uint8_t)lroundf(a * 255);
            }
    canvas_free(&cv);
    return drawn;
}

bool glyphs_draw_layout(uint32_t w, uint32_t h, const uint8_t *lin, uint32_t row, uint32_t s, uint8_t *out) {
    const LayoutIcon *li = s >= 2 && s <= 4 ? find_layout_icon(w, h, lin, row) : NULL;
    if (li) {
        bool uses_face = layout_code_uses_face(li->code);
        int kind;
        uint32_t gen = generation(uses_face, &kind);
        if (layout_cached(gen, li->code, w, h, s, out, w * s)) return true;
        int face[2][FACE_SLOTS], lswap = -1;
        if (uses_face) memcpy(face, g_face, sizeof face), lswap = g_letter_swap;
        else fill_menu_face(face);
        if (layout_draw(li, w, h, lin, row, s, out, w * s, kind, face, lswap, uses_face)) {
            layout_cache_add(gen, li->code, w, h, s, out, w * s);
            static int nlog;
            if (nlog++ < 16) LOG("[glyphs] layout icon %04X (%ux%u) drawn %ux: %s icons\n", li->code, w, h, s, k_kind_names[kind]);
            return true;
        }
    }
    uint8_t *plain = malloc((uint64_t)w * h);  // (the game's own, or something else there now: enlarged)
    if (plain) for (uint32_t y = 0; y < h; y++) memcpy(plain + (uint64_t)y * w, lin + (uint64_t)y * row, w);
    if (!plain || !text_upscale(plain, w, h, s, true, 0, 0, out)) memset(out, 0, (uint64_t)w * s * h * s);
    free(plain);
    return li != NULL;
}

bool glyphs_apply_layout(uint32_t format, uint32_t w, uint32_t h, uint8_t *lin, uint32_t row) {
    if (format != FMT_R8) return false;
    const LayoutIcon *li = find_layout_icon(w, h, lin, row);
    if (!li) return false;
    bool uses_face = layout_code_uses_face(li->code);
    int kind;
    uint32_t gen = generation(uses_face, &kind);
    if (layout_cached(gen, li->code, w, h, 1, lin, row)) return true;
    int face[2][FACE_SLOTS], lswap = -1;
    if (uses_face) memcpy(face, g_face, sizeof face), lswap = g_letter_swap;
    else fill_menu_face(face);
    bool drawn = layout_draw(li, w, h, lin, row, 1, lin, row, kind, face, lswap, uses_face);
    if (drawn) layout_cache_add(gen, li->code, w, h, 1, lin, row);
    static int nlog;
    if (nlog++ < 16) LOG("[glyphs] layout icon %04X (%ux%u): %s icons%s\n", li->code, w, h, k_kind_names[kind], drawn ? "" : ", kept");
    return true;
}
