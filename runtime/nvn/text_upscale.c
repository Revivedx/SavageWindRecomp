// Gameplay > Sharper text: the game's bitmap font sheets, enlarged on the player's machine.
//
// BOTW's Latin, Cyrillic and Japanese text comes from bitmap fonts (Normal_00.bffnt and the like: BC4 sheets of up to
// 1024x1024 with cells of 18x22 to 91x110), made for 720p and 1080p. At 1440p and 4K their letters are stretched, and text
// looks soft next to everything else. There are no outlines to draw them from, so a sheet is enlarged: nothing here
// comes from anywhere but the sheet (no neural network, no other font), and nothing of Nintendo's is shipped.
//
//   1. Catmull-Rom interpolation of the coverage: a smooth surface through the original texels.
//   2. The edge stays where that surface crosses half of the local peak, the place the original's antialiasing puts
//      it. Half of the *local* peak, because a stroke thinner than a texel never reaches full coverage, and a fixed
//      threshold would thin it or lose it. The letters' weight stays (at 4x their total coverage changes by 0.1% in
//      Normal_00 and Special_00, 2.7% in the small Caption_00).
//   3. The ramp across the edge is narrowed to 0.6 of a source texel. Not further: a ramp of about one new texel looks
//      sharper in a still picture, but it rounds corners into blobs, and the letters look painted.
//
// NormalS_00 only gets step 1: its R8 texels aren't coverage (they gather at 0, 128 and 255) and the game's shader
// reads them in its own way. Edges drawn into them made its letters fat and notched ("Start", "Cancel").
//
// An enlarged sheet gets mip levels and a sampler that uses them (textures.c): text is often drawn smaller than it, and
// then its narrow edges alias into stair steps on every diagonal.
//
// The sheets are told from other textures by their contents: fs.c hashes the ones in the game's own font archives.
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "text_upscale.h"

#define MAX_SCALE 4
#define EDGE_HALF_RAMP 0.3f  // half the ramp across an edge, in source texels: the coverage it spans around 0.5
#define MAX_SHEETS 64

static uint64_t sheets[MAX_SHEETS];
static size_t sheet_size[MAX_SHEETS];
static const TextSheetInfo *sheet_info[MAX_SHEETS];
static int nsheets;

// (the whole sheet: the first rows of one can be empty, and the same as any other texture's. In four lanes of 8 bytes: a menu's
// first frame asks it of every one-channel texture it brings, 1 MB for the largest, and a byte at a time took a
// millisecond for each MB. Never kept beyond this run.)
static uint64_t sheet_hash(const uint8_t *p, size_t n) {
    uint64_t h[4] = {0xcbf29ce484222325ull ^ n, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull}, r;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t v[4];
        memcpy(v, p + i, 32);
        for (int k = 0; k < 4; k++) h[k] = (h[k] ^ v[k]) * 0x9E3779B97F4A7C15ull, h[k] ^= h[k] >> 29;
    }
    r = h[0];
    for (int k = 1; k < 4; k++) r = (r ^ h[k]) * 0x100000001b3ull, r ^= r >> 31;
    for (; i < n; i++) r = (r ^ p[i]) * 0x100000001b3ull;
    return r ^ r >> 32;
}

void text_sheet_add(const uint8_t *sheet, size_t bytes, const TextSheetInfo *info) {
    if (nsheets < MAX_SHEETS) sheet_info[nsheets] = info, sheet_size[nsheets] = bytes, sheets[nsheets++] = sheet_hash(sheet, bytes);
}

int text_sheet_count(void) { return nsheets; }

// Gameplay > Sharper menus: the menus' one-channel textures (BC4, R8), told apart the same way: fs.c hashes the ones in
// the game's layout archives. There are about 600, so an open-addressed table rather than a list.
#define MENU_TEX_BITS 12
static uint64_t menu_tex[1 << MENU_TEX_BITS];
static int nmenu;

void menu_tex_add(const uint8_t *texels, size_t bytes) {
    if (nmenu >= (1 << MENU_TEX_BITS) / 2) return;
    uint64_t h = sheet_hash(texels, bytes) | 1;  // (| 1: 0 marks an empty slot)
    for (uint32_t i = (uint32_t)h >> 3;; i++) {
        uint64_t *e = &menu_tex[i & ((1 << MENU_TEX_BITS) - 1)];
        if (*e == h) return;
        if (!*e) { *e = h; nmenu++; return; }
    }
}

int menu_tex_count(void) { return nmenu; }

bool menu_tex_known(const uint8_t *texels, size_t bytes) {
    if (!nmenu) return false;
    uint64_t h = sheet_hash(texels, bytes) | 1;
    for (uint32_t i = (uint32_t)h >> 3;; i++) {
        uint64_t e = menu_tex[i & ((1 << MENU_TEX_BITS) - 1)];
        if (e == h) return true;
        if (!e) return false;
    }
}

static int sheet_find(const uint8_t *texels, size_t bytes) {
    uint64_t h = 0;
    for (int i = 0; i < nsheets; i++) {
        if (sheet_size[i] != bytes) continue;  // (most textures: not read)
        if (!h) h = sheet_hash(texels, bytes);
        if (sheets[i] == h) return i;
    }
    return -1;
}

bool text_sheet_known(const uint8_t *texels, size_t bytes) { return sheet_find(texels, bytes) >= 0; }

const TextSheetInfo *text_sheet_info(const uint8_t *texels, size_t bytes) {
    int i = sheet_find(texels, bytes);
    return i < 0 ? NULL : sheet_info[i];
}

static void catmull_weights(float t, float w[4]) {
    float t2 = t * t, t3 = t2 * t;
    w[0] = -0.5f * t3 + t2 - 0.5f * t;
    w[1] = 1.5f * t3 - 2.5f * t2 + 1;
    w[2] = -1.5f * t3 + 2 * t2 + 0.5f * t;
    w[3] = 0.5f * t3 - 0.5f * t2;
}

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// The source texels a texel's interpolation may read, per column (or row): its cell's, with the gutter before it
// (cell 0 or a sheet without cells: the whole sheet). Rows count from the bottom (as stored); cells from the top.
static void cell_span(uint32_t n, uint32_t cell, bool flip, int *lo, int *hi) {
    for (uint32_t i = 0; i < n; i++) {
        if (!cell) { lo[i] = 0, hi[i] = (int)n - 1; continue; }
        uint32_t t = flip ? n - 1 - i : i, a = t / (cell + 1) * (cell + 1), b = a + cell < n - 1 ? a + cell : n - 1;
        lo[i] = flip ? (int)(n - 1 - b) : (int)a, hi[i] = flip ? (int)(n - 1 - a) : (int)b;
    }
}

// The three passes below, by source row: each row only reads the source (or the finished pass before it) and writes
// its own rows, so they run on several threads. One 512x512 sheet at 4x took 18 ms on one thread (an M4), and a menu
// uploads dozens of sheets in the frame it opens: 159 ms of a 214 ms frame when the map first opened.
typedef struct {
    const uint8_t *src;
    uint8_t *dst;
    float *row;
    uint8_t *peak;
    const int *xlo, *xhi, *ylo, *yhi;
    uint32_t w, h, scale, dw;
    bool edges;
    float (*wt)[4];
    const int *shift;
} Up;

static void up_horizontal(const Up *u, uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; y++) {
        const uint8_t *in = u->src + (size_t)y * u->w;
        float *out = u->row + (size_t)y * u->dw;
        for (uint32_t x = 0; x < u->w; x++)
            for (uint32_t s = 0; s < u->scale; s++) {
                int b = (int)x + u->shift[s], lo = u->xlo[x], hi = u->xhi[x];
                const float *k = u->wt[s];
                out[x * u->scale + s] = k[0] * in[clampi(b - 1, lo, hi)] + k[1] * in[clampi(b, lo, hi)] +
                                        k[2] * in[clampi(b + 1, lo, hi)] + k[3] * in[clampi(b + 2, lo, hi)];
            }
    }
}

static void up_peak(const Up *u, uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; y++)
        for (uint32_t x = 0; x < u->w; x++) {
            uint8_t m = 0;
            for (int j = -1; j <= 1; j++)
                for (int i = -1; i <= 1; i++) {
                    uint8_t v = u->src[(size_t)clampi((int)y + j, u->ylo[y], u->yhi[y]) * u->w +
                                       clampi((int)x + i, u->xlo[x], u->xhi[x])];
                    if (v > m) m = v;
                }
            u->peak[(size_t)y * u->w + x] = m;
        }
}

static void up_vertical(const Up *u, uint32_t y0, uint32_t y1) {
    uint32_t dw = u->dw, scale = u->scale;
    for (uint32_t y = y0; y < y1; y++)
        for (uint32_t s = 0; s < scale; s++) {
            int b = (int)y + u->shift[s], lo = u->ylo[y], hi = u->yhi[y];
            const float *k = u->wt[s];
            const float *r0 = u->row + (size_t)clampi(b - 1, lo, hi) * dw, *r1 = u->row + (size_t)clampi(b, lo, hi) * dw,
                        *r2 = u->row + (size_t)clampi(b + 1, lo, hi) * dw, *r3 = u->row + (size_t)clampi(b + 2, lo, hi) * dw;
            uint8_t *out = u->dst + (size_t)(y * scale + s) * dw;
            for (uint32_t x = 0; x < dw; x++) {
                float v = k[0] * r0[x] + k[1] * r1[x] + k[2] * r2[x] + k[3] * r3[x];
                if (!u->edges) {
                    out[x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v + 0.5f);
                    continue;
                }
                float m = u->peak[(size_t)y * u->w + x / scale];
                if (m < 8) {  // (the empty padding between cells stays empty)
                    out[x] = 0;
                    continue;
                }
                float t = (v / m - (0.5f - EDGE_HALF_RAMP)) / (2 * EDGE_HALF_RAMP);  // 0 outside the edge, 1 inside
                t = t < 0 ? 0 : t > 1 ? 1 : t;
                out[x] = (uint8_t)(m * (t * t * (3 - 2 * t)) + 0.5f);
            }
        }
}

// Rows [0, n) of one pass on up to ROW_THREADS threads, this one included. Small sheets (under 256x256 texels of
// output) stay on this thread: starting the others would cost more than the rows.
#define ROW_THREADS 6
typedef struct { void (*fn)(const Up *, uint32_t, uint32_t); const Up *u; uint32_t y0, y1; } RowJob;
static void *row_thread(void *arg) {
    RowJob *j = arg;
    j->fn(j->u, j->y0, j->y1);
    return NULL;
}
static void rows_parallel(void (*fn)(const Up *, uint32_t, uint32_t), const Up *u, uint32_t n, uint64_t texels) {
    uint32_t nt = texels < 65536 || n < ROW_THREADS * 4 ? 1 : ROW_THREADS;
    if (!texels) return;
    RowJob job[ROW_THREADS];
    pthread_t th[ROW_THREADS];
    bool started[ROW_THREADS] = {false};
    for (uint32_t i = 0; i < nt; i++) job[i] = (RowJob){fn, u, (uint32_t)((uint64_t)n * i / nt), (uint32_t)((uint64_t)n * (i + 1) / nt)};
    for (uint32_t i = 1; i < nt; i++) started[i] = pthread_create(&th[i], NULL, row_thread, &job[i]) == 0;
    fn(u, job[0].y0, job[0].y1);
    for (uint32_t i = 1; i < nt; i++) {
        if (started[i]) pthread_join(th[i], NULL);
        else fn(u, job[i].y0, job[i].y1);  // (no thread to be had: here)
    }
}

bool text_upscale(const uint8_t *src, uint32_t w, uint32_t h, uint32_t scale, bool edges, uint32_t cell_w, uint32_t cell_h,
                  uint8_t *dst) {
    if (scale < 2 || scale > MAX_SCALE || !w || !h) return false;
    uint32_t dw = w * scale;
    float *row = malloc(sizeof(float) * (size_t)dw * h);  // horizontally interpolated, one row per source row
    uint8_t *peak = malloc((size_t)w * h);                // the highest coverage around each source texel
    int *xlo = malloc(sizeof(int) * w), *xhi = malloc(sizeof(int) * w), *ylo = malloc(sizeof(int) * h),
        *yhi = malloc(sizeof(int) * h);
    if (!row || !peak || !xlo || !xhi || !ylo || !yhi) {
        free(row), free(peak), free(xlo), free(xhi), free(ylo), free(yhi);
        return false;
    }
    // (a letter's interpolation stays in its cell: across the one-texel gutter it reached the next cell's first row,
    // and the quads, which reach a little past their cells, showed a "y"'s old descender under it)
    cell_span(w, cell_w, false, xlo, xhi);
    cell_span(h, cell_h, true, ylo, yhi);

    float wt[MAX_SCALE][4];
    int shift[MAX_SCALE];
    for (uint32_t s = 0; s < scale; s++) {
        float p = (s + 0.5f) / scale - 0.5f;  // (texel centres of the new size, in source texels)
        shift[s] = (int)floorf(p);
        catmull_weights(p - floorf(p), wt[s]);
    }
    Up u = {src, dst, row, peak, xlo, xhi, ylo, yhi, w, h, scale, dw, edges, wt, shift};
    uint64_t texels = (uint64_t)dw * h * scale;
    rows_parallel(up_horizontal, &u, h, texels);
    rows_parallel(up_peak, &u, h, edges ? texels : 0);
    rows_parallel(up_vertical, &u, h, texels);
    free(row), free(peak), free(xlo), free(xhi), free(ylo), free(yhi);
    return true;
}
