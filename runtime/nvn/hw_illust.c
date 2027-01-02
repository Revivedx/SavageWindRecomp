// Console illustrations for the device in use.
//
// The pause menu's Controls page (Layout/Common.sblarc, PaAllControllerTipsNN_00) explains the buttons over two
// drawings of the Switch: Nt_NNillust_00, the console from the front (576x288), and Nt_NNillust_01, from the top
// (576x100), R8G8 textures (grey, alpha) the layout tints. They are recognised on upload by size and contents, like the
// button glyphs (runtime/nvn/glyphs.c), and redrawn here for the device in use (the Steam Deck, an Xbox controller, a
// DualSense, a DualShock 4: glyphs_console): flat shapes in the original's greys (body 193 with a 3-texel outline of 135, bezel 103,
// screen 5, controls 13 / 29 / 55), so the page keeps its look; the page's lines are moved to that device's buttons
// (hw_illust_layout). The tips (PaMessageTipsDrcImageNN_00) show close-ups of the Switch (Nt_GamePadIllustSnn_00..03):
// they become the same parts of the device's drawing, enlarged. Labels are strokes, not a font. Nothing of Nintendo's, Valve's, Microsoft's or Sony's is shipped:
// the original is only measured, never copied, and the devices are drawn from their buttons' positions.
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "hw_illust.h"

typedef struct { uint16_t w, h; uint64_t hash; } Original;
static const Original k_originals[HW_ILLUST_COUNT] = {
    {576, 288, 0x8b42a6ff21f5dea4ull},  // Nt_NNillust_00 (FNV-1a of the texels, 1.6.0)
    {576, 100, 0x6e2b71b7ed623592ull},  // Nt_NNillust_01
    {228, 228, 0x158bd8dd5cc131c3ull},  // Nt_GamePadIllustSnn_00 (the tips' close-ups: ZL / L)
    {228, 228, 0x5ba630897a05fb12ull},  // Nt_GamePadIllustSnn_01 (ZR / R)
    {228, 228, 0x1c122818005987b1ull},  // Nt_GamePadIllustSnn_02 (the face buttons, the right stick)
    {228, 228, 0x1ae381a3464910a6ull},  // Nt_GamePadIllustSnn_03 (the left stick, the d-pad)
};

int hw_illust_which(uint32_t w, uint32_t h, const uint8_t *lin, uint32_t row) {
    uint64_t hash = 0;
    for (int i = 0; i < HW_ILLUST_COUNT; i++) {
        if (k_originals[i].w != w || k_originals[i].h != h) continue;
        if (!hash) {  // (once: the close-ups share a size)
            hash = 0xcbf29ce484222325ull;
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w * 2; x++) hash = (hash ^ lin[(uint64_t)y * row + x]) * 0x100000001b3ull;
        }
        if (hash == k_originals[i].hash) return i;
    }
    return -1;
}

// ---- shapes: signed distances (texels, y down), drawn with a one-texel soft edge
typedef enum { SH_CIRCLE, SH_BOX, SH_SEG, SH_ELLIPSE } ShapeType;
typedef struct { ShapeType t; float p[4], r; } Shape;

static float maxf(float a, float b) { return a > b ? a : b; }
static float minf(float a, float b) { return a < b ? a : b; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static float sd(const Shape *s, float x, float y) {
    switch (s->t) {
    case SH_CIRCLE: return hypotf(x - s->p[0], y - s->p[1]) - s->r;
    case SH_ELLIPSE:  // centre, radii (near the edge, about the distance)
        return (hypotf((x - s->p[0]) / s->p[2], (y - s->p[1]) / s->p[3]) - 1) * minf(s->p[2], s->p[3]);
    case SH_BOX: {  // centre, half sizes, corner radius
        float qx = fabsf(x - s->p[0]) - s->p[2] + s->r, qy = fabsf(y - s->p[1]) - s->p[3] + s->r;
        return hypotf(maxf(qx, 0), maxf(qy, 0)) + minf(maxf(qx, qy), 0) - s->r;
    }
    default: {  // a segment, r thick on each side
        float dx = s->p[2] - s->p[0], dy = s->p[3] - s->p[1];
        float h = clampf(((x - s->p[0]) * dx + (y - s->p[1]) * dy) / maxf(dx * dx + dy * dy, 1e-6f), 0, 1);
        return hypotf(x - s->p[0] - dx * h, y - s->p[1] - dy * h) - s->r;
    }
    }
}
static Shape circle(float x, float y, float r) { return (Shape){SH_CIRCLE, {x, y}, r}; }
static Shape box(float x, float y, float hw, float hh, float r) { return (Shape){SH_BOX, {x, y, hw, hh}, r}; }
static Shape seg(float ax, float ay, float bx, float by, float r) { return (Shape){SH_SEG, {ax, ay, bx, by}, r}; }
static Shape ellipse(float x, float y, float rx, float ry) { return (Shape){SH_ELLIPSE, {x, y, rx, ry}, 0}; }

typedef struct { uint8_t *lin; uint32_t w, h, row; } Paint;

// Paints shape s in grey l over what is there (alpha "over"); ring > 0: only a band that thick on its edge
static void paint_ring(Paint *p, Shape s, float ring, uint8_t l) {
    float x0, y0, x1, y1, m = s.r + ring + 2;
    if (s.t == SH_BOX) x0 = s.p[0] - s.p[2] - ring - 2, x1 = s.p[0] + s.p[2] + ring + 2, y0 = s.p[1] - s.p[3] - ring - 2,
                       y1 = s.p[1] + s.p[3] + ring + 2;
    else if (s.t == SH_CIRCLE) x0 = s.p[0] - m, x1 = s.p[0] + m, y0 = s.p[1] - m, y1 = s.p[1] + m;
    else x0 = minf(s.p[0], s.p[2]) - m, x1 = maxf(s.p[0], s.p[2]) + m, y0 = minf(s.p[1], s.p[3]) - m, y1 = maxf(s.p[1], s.p[3]) + m;
    int X0 = (int)maxf(floorf(x0), 0), X1 = (int)minf(ceilf(x1), (float)p->w), Y0 = (int)maxf(floorf(y0), 0),
        Y1 = (int)minf(ceilf(y1), (float)p->h);
    for (int y = Y0; y < Y1; y++)
        for (int x = X0; x < X1; x++) {
            float d = sd(&s, x + 0.5f, y + 0.5f);
            if (ring > 0) d = fabsf(d + ring / 2) - ring / 2;
            float c = clampf(0.5f - d, 0, 1);
            if (c <= 0) continue;
            uint8_t *t = p->lin + (uint64_t)y * p->row + x * 2;
            float a0 = t[1] / 255.0f, a = c + a0 * (1 - c);
            t[0] = (uint8_t)lroundf((l * c + t[0] * a0 * (1 - c)) / maxf(a, 1e-6f));
            t[1] = (uint8_t)lroundf(a * 255);
        }
}
static void paint(Paint *p, Shape s, uint8_t l) { paint_ring(p, s, 0, l); }

// ---- stroke labels (capitals and digits, h tall, centred on cx, cy)
static void label(Paint *p, const char *s, float cx, float cy, float h, uint8_t l) {
    float w = h * 0.62f, gap = h * 0.28f, t = maxf(h * 0.09f, 0.8f);
    float x = cx - (strlen(s) * w + (strlen(s) - 1) * gap) / 2, top = cy - h / 2, bot = cy + h / 2, mid = cy;
    for (; *s; s++, x += w + gap) {
        float r = x + w, c = x + w / 2;
        switch (*s) {
        case 'A':
            paint(p, seg(x, bot, c, top, t), l), paint(p, seg(c, top, r, bot, t), l);
            paint(p, seg(x + w * 0.22f, mid + h * 0.12f, r - w * 0.22f, mid + h * 0.12f, t), l);
            break;
        case 'B':
            paint(p, seg(x, top, x, bot, t), l);
            paint(p, seg(x, top, r - w * 0.3f, top, t), l), paint(p, seg(x, mid, r - w * 0.25f, mid, t), l);
            paint(p, seg(x, bot, r - w * 0.25f, bot, t), l);
            paint(p, seg(r - w * 0.3f, top, r - w * 0.05f, top + h * 0.12f, t), l);
            paint(p, seg(r - w * 0.05f, top + h * 0.12f, r - w * 0.05f, mid - h * 0.12f, t), l);
            paint(p, seg(r - w * 0.05f, mid - h * 0.12f, r - w * 0.3f, mid, t), l);
            paint(p, seg(r - w * 0.25f, mid, r, mid + h * 0.13f, t), l);
            paint(p, seg(r, mid + h * 0.13f, r, bot - h * 0.13f, t), l);
            paint(p, seg(r, bot - h * 0.13f, r - w * 0.25f, bot, t), l);
            break;
        case 'X': paint(p, seg(x, top, r, bot, t), l), paint(p, seg(r, top, x, bot, t), l); break;
        case 'Y':
            paint(p, seg(x, top, c, mid, t), l), paint(p, seg(r, top, c, mid, t), l), paint(p, seg(c, mid, c, bot, t), l);
            break;
        case 'L': paint(p, seg(x, top, x, bot, t), l), paint(p, seg(x, bot, r, bot, t), l); break;
        case 'T': paint(p, seg(x, top, r, top, t), l), paint(p, seg(c, top, c, bot, t), l); break;
        case 'R':
            paint(p, seg(x, top, x, bot, t), l), paint(p, seg(x, top, r - w * 0.3f, top, t), l);
            paint(p, seg(r - w * 0.3f, top, r, top + h * 0.15f, t), l), paint(p, seg(r, top + h * 0.15f, r, mid - h * 0.12f, t), l);
            paint(p, seg(r, mid - h * 0.12f, r - w * 0.3f, mid, t), l), paint(p, seg(x, mid, r - w * 0.3f, mid, t), l);
            paint(p, seg(r - w * 0.35f, mid, r, bot, t), l);
            break;
        case '1': paint(p, seg(c, top, c, bot, t), l), paint(p, seg(c, top, x + w * 0.1f, top + h * 0.22f, t), l); break;
        case '2':
            paint(p, seg(x, top + h * 0.15f, x + w * 0.3f, top, t), l), paint(p, seg(x + w * 0.3f, top, r - w * 0.3f, top, t), l);
            paint(p, seg(r - w * 0.3f, top, r, top + h * 0.15f, t), l), paint(p, seg(r, top + h * 0.15f, r, top + h * 0.35f, t), l);
            paint(p, seg(r, top + h * 0.35f, x, bot, t), l), paint(p, seg(x, bot, r, bot, t), l);
            break;
        default: break;
        }
    }
}

// The palette of the originals
enum { OUTLINE = 135, BODY = 193, BEZEL = 103, SCREEN = 5, DARK = 13, BUTTON = 29, CAP = 55, PAD = 172, MARK = 150 };

// The body: its pieces as one shape, their joins rounded `k` texels (a controller's grips flow into it), less `cut`
// (the arch between a controller's grips; NULL: none), its edges rounded too; the outline colour, then the body 3 in,
// in `shade` where it is inside one of the `ntone` shapes `tone` (a controller's band, up to the outline)
static void body_tone(Paint *p, const Shape *parts, int n, float k, const Shape *cut, const Shape *tone, int ntone,
                      uint8_t shade) {
    for (uint32_t y = 0; y < p->h; y++)
        for (uint32_t x = 0; x < p->w; x++) {
            float d = 1e9f, px = x + 0.5f, py = y + 0.5f;
            for (int i = 0; i < n; i++) {
                float e = sd(&parts[i], px, py);
                if (k > 0) {  // (polynomial smooth minimum)
                    float hh = clampf(0.5f + 0.5f * (e - d) / k, 0, 1);
                    d = e * (1 - hh) + d * hh - k * hh * (1 - hh);
                } else d = minf(d, e);
            }
            if (cut) {  // (smooth maximum with the cut's outside)
                float e = -sd(cut, px, py), kc = 10, hh = clampf(0.5f - 0.5f * (e - d) / kc, 0, 1);
                d = e * (1 - hh) + d * hh + kc * hh * (1 - hh);
            }
            float c = clampf(0.5f - d, 0, 1);
            if (c <= 0) continue;
            float in = clampf(0.5f - (d + 3), 0, 1), fill = BODY;
            for (int i = 0; i < ntone; i++) {
                float g = clampf(0.5f - sd(&tone[i], px, py), 0, 1);
                fill = fill * (1 - g) + shade * g;
            }
            uint8_t *t = p->lin + (uint64_t)y * p->row + x * 2;
            float a0 = t[1] / 255.0f, a = c + a0 * (1 - c), l = OUTLINE * (1 - in) + fill * in;
            t[0] = (uint8_t)lroundf((l * c + t[0] * a0 * (1 - c)) / maxf(a, 1e-6f));
            t[1] = (uint8_t)lroundf(a * 255);
        }
}
static void body_k(Paint *p, const Shape *parts, int n, float k) { body_tone(p, parts, n, k, NULL, NULL, 0, 0); }
static void body(Paint *p, const Shape *parts, int n) { body_k(p, parts, n, 0); }

static void stick(Paint *p, float x, float y) {
    paint(p, circle(x, y, 17), DARK);
    paint(p, circle(x, y, 14), CAP);
    paint_ring(p, circle(x, y, 10), 1.4f, BUTTON);
}

static void face_button_r(Paint *p, float x, float y, const char *s, float r) {
    paint(p, circle(x, y, r), CAP);
    paint(p, circle(x, y, r * 0.8f), BUTTON);
    label(p, s, x, y, r * 0.8f, MARK);
}
static void face_button(Paint *p, float x, float y, const char *s) { face_button_r(p, x, y, s, 7.5f); }

static void dpad(Paint *p, float x, float y) {
    paint(p, box(x, y, 17, 6.5f, 2.5f), DARK), paint(p, box(x, y, 6.5f, 17, 2.5f), DARK);
    paint(p, box(x, y, 15.5f, 5, 2), CAP), paint(p, box(x, y, 5, 15.5f, 2), CAP);
    for (int i = 0; i < 4; i++) {  // the arrows' notches
        float dx = i == 2 ? -10.5f : i == 3 ? 10.5f : 0, dy = i == 0 ? -10.5f : i == 1 ? 10.5f : 0;
        paint(p, circle(x + dx, y + dy, 1.8f), BUTTON);
    }
}

static void trackpad(Paint *p, float x, float y) {
    paint(p, box(x, y, 26, 28, 7), OUTLINE);
    paint(p, box(x, y, 24, 26, 6), PAD);
}

static void pill(Paint *p, float x, float y, float hw, float hh) {
    paint(p, box(x, y, hw, hh, hh), BUTTON);
}

static void grille(Paint *p, float x, float y) {  // the speaker's holes
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 6 - (r & 1); c++) paint(p, circle(x - 10 + c * 4 + (r & 1) * 2, y - 4 + r * 4, 1.1f), BEZEL);
}

// The front: as the original, 576x288, the body from x 18 to 558, the screen nearly its height. Each side: the d-pad /
// face buttons outside at the top, the stick inside, the trackpad under it, STEAM / ... and the speaker under that;
// View / Menu above the stick. (The trackpads sit a little outward: the Controls page's left and right stick lines
// come up the gap between them and the screen.)
static void deck_drawn(Paint *p) {
    const Shape parts[] = {box(288, 144, 270, 108, 46)};
    body(p, parts, 1);
    paint(p, box(288, 144, 160, 101, 10), BEZEL);
    paint(p, box(288, 144, 145, 90, 3), SCREEN);
    dpad(p, 47, 73);
    stick(p, 106, 84);
    trackpad(p, 86, 146);
    pill(p, 80, 50, 6, 4);                                   // View
    paint(p, box(86, 190, 13, 5.5f, 2.5f), BUTTON);          // STEAM
    grille(p, 86, 212);
    face_button(p, 529, 60, "Y");
    face_button(p, 516, 73, "X");
    face_button(p, 542, 73, "B");
    face_button(p, 529, 86, "A");
    stick(p, 470, 84);
    trackpad(p, 490, 146);
    pill(p, 496, 50, 6, 4);                                  // Menu
    paint(p, box(490, 190, 13, 5.5f, 2.5f), BUTTON);         // ...
    for (int i = -1; i <= 1; i++) paint(p, circle(490 + i * 4.5f, 190, 1.2f), MARK);
    grille(p, 490, 212);
}

// The top: the shoulders at the ends (bumper in front, trigger behind), the power and volume buttons, the vents
static void deck_top_drawn(Paint *p) {
    paint(p, box(76, 24, 44, 14, 8), DARK), paint(p, box(76, 24, 42, 12, 7), CAP);      // L2
    paint(p, box(500, 24, 44, 14, 8), DARK), paint(p, box(500, 24, 42, 12, 7), CAP);    // R2
    const Shape parts[] = {box(288, 58, 270, 26, 20)};
    body(p, parts, 1);
    paint(p, box(76, 40, 48, 8, 6), DARK), paint(p, box(76, 40, 46, 6, 5), BUTTON);     // L1
    paint(p, box(500, 40, 48, 8, 6), DARK), paint(p, box(500, 40, 46, 6, 5), BUTTON);   // R1
    label(p, "L2", 56, 22, 9, BODY), label(p, "R2", 520, 22, 9, BODY);  // (out of the way of the line's dot)
    label(p, "L1", 76, 58, 8, OUTLINE), label(p, "R1", 500, 58, 8, OUTLINE);
    pill(p, 196, 36, 9, 3.5f);                                                            // power
    pill(p, 236, 36, 16, 3.5f);                                                           // volume
    for (int i = 0; i < 6; i++) paint(p, box(300 + i * 9, 50, 2, 9, 1), BEZEL);       // vents
    paint(p, box(380, 40, 7, 3.5f, 3), BUTTON);                                           // USB-C
    paint_ring(p, circle(404, 40, 3.5f), 1.4f, BUTTON);                                   // headphones
    paint(p, box(288, 86, 140, 8, 3), BEZEL);                                             // the screen's edge, below
}

// ---- controllers: a body with two grips, as the original's console is drawn (same greys and outline), about as tall
// as the texture so the Controls page shows it large. Positions measured off front photos of each one (x, y in texels).

// PlayStation's face symbols, cut in grey on a dark button
static void ps_symbol(Paint *p, float x, float y, int which, uint8_t l) {
    float r = 5.2f, t = 0.9f;
    switch (which) {
    case 0:  // triangle
        paint(p, seg(x, y - r, x - r * 0.9f, y + r * 0.6f, t), l), paint(p, seg(x - r * 0.9f, y + r * 0.6f, x + r * 0.9f, y + r * 0.6f, t), l);
        paint(p, seg(x + r * 0.9f, y + r * 0.6f, x, y - r, t), l);
        break;
    case 1: paint_ring(p, box(x, y, r * 0.75f, r * 0.75f, 0.5f), t * 2, l); break;  // square
    case 2: paint_ring(p, circle(x, y, r * 0.85f), t * 2, l); break;                 // circle
    default:  // cross
        paint(p, seg(x - r * 0.75f, y - r * 0.75f, x + r * 0.75f, y + r * 0.75f, t), l);
        paint(p, seg(x + r * 0.75f, y - r * 0.75f, x - r * 0.75f, y + r * 0.75f, t), l);
        break;
    }
}

static void pad_stick(Paint *p, float x, float y, float r) {
    paint(p, circle(x, y, r), DARK);
    paint(p, circle(x, y, r * 0.8f), CAP);
    paint_ring(p, circle(x, y, r * 0.55f), 1.4f, BUTTON);
}

// Xbox Series: the left stick above the d-pad on the left, the face buttons above the right stick; the Xbox button
// at the top centre, View and Menu below it, Share under them; the bumpers over the top edge
static void xbox_drawn(Paint *p) {
    // (an Xbox One / Series controller is 153 x 102 mm from the front: the photo's positions, its width to that)
    // Its shape: narrow shoulders, the grips spread outwards down to well apart, a nearly flat edge between them; its
    // black band along the top, from bumper to bumper and down around the guide button
    paint(p, box(182, 14, 48, 10, 9), DARK), paint(p, box(394, 14, 48, 10, 9), DARK);  // the bumpers, behind
    const Shape parts[] = {
        box(288, 102, 128, 86, 44),
        circle(168, 72, 50), circle(408, 72, 50),                  // the shoulders
        seg(153, 130, 144, 208, 40), seg(423, 130, 432, 208, 40),  // the grips
    };
    const Shape band[] = {box(288, 4, 100, 19, 4), ellipse(288, 18, 70, 44)};
    body_tone(p, parts, 5, 46, NULL, band, 2, BUTTON);
    paint(p, circle(180, 86, 27), OUTLINE), paint(p, circle(180, 86, 25.5f), BODY);      // the sticks' and d-pad's rims
    paint(p, circle(340, 142, 27), OUTLINE), paint(p, circle(340, 142, 25.5f), BODY);
    paint(p, circle(234, 148, 25), OUTLINE), paint(p, circle(234, 148, 23.5f), BODY);
    pad_stick(p, 180, 86, 23);
    paint(p, circle(234, 148, 22), DARK), paint(p, circle(234, 148, 20.5f), BUTTON);     // the d-pad's base
    paint(p, box(234, 148, 16, 5.5f, 2), CAP), paint(p, box(234, 148, 5.5f, 16, 2), CAP);
    pad_stick(p, 340, 142, 23);
    face_button_r(p, 402, 59, "Y", 10.5f);
    face_button_r(p, 375, 86, "X", 10.5f);
    face_button_r(p, 429, 86, "B", 10.5f);
    face_button_r(p, 402, 113, "A", 10.5f);
    paint(p, circle(288, 41, 13.5f), CAP), paint(p, circle(288, 41, 11.5f), BODY);      // the guide button (plain: no logo)
    paint(p, circle(257, 81, 6.5f), BUTTON), paint(p, circle(319, 81, 6.5f), BUTTON);   // View, Menu
    paint_ring(p, box(255.5f, 79.5f, 2, 1.6f, 0.4f), 0.8f, MARK), paint_ring(p, box(258.5f, 82.5f, 2, 1.6f, 0.4f), 0.8f, MARK);
    for (int i = -1; i <= 1; i++) paint(p, seg(316, 81 + i * 2.2f, 322, 81 + i * 2.2f, 0.55f), MARK);
    paint(p, box(288, 102, 8.5f, 4.2f, 4), BUTTON);                                     // Share (the Series')
}

static void deck_front(Paint *p) {
    deck_drawn(p);
}
static void deck_top(Paint *p) {
    deck_top_drawn(p);
}

static void xbox_front(Paint *p) {
    xbox_drawn(p);
}

// Outlines the shapes above can't make: a closed line of quadratic curves, each row a curve's control point and its end,
// where the next one starts
typedef struct { float cx, cy, x, y; } Curve;
#define CURVES(c) (c), (int)(sizeof(c) / sizeof *(c))

// Paints the outline placed by `at` (x' = at[0] x + at[2] y + at[4], y' = at[1] x + at[3] y + at[5]; NULL: as it is), in
// greys `top` to `bottom`, with an edge `line` thick inside it
static void paint_curves(Paint *p, const Curve *q, int n, const float *at, float line, uint8_t edge, uint8_t top, uint8_t bottom) {
    enum { STEPS = 8, MOST = 12 * STEPS };
    static const float as_is[6] = {1, 0, 0, 1, 0, 0};
    float pt[MOST + 1][2], x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    int m = 0;
    if (!at) at = as_is;
    for (int i = 0; i < n && m < MOST; i++) {
        const Curve *a = &q[(i + n - 1) % n], *b = &q[i];
        for (int k = 0; k < STEPS; k++, m++) {
            float t = k / (float)STEPS, u = 1 - t;
            float x = u * u * a->x + 2 * u * t * b->cx + t * t * b->x, y = u * u * a->y + 2 * u * t * b->cy + t * t * b->y;
            pt[m][0] = at[0] * x + at[2] * y + at[4], pt[m][1] = at[1] * x + at[3] * y + at[5];
            x0 = minf(x0, pt[m][0]), x1 = maxf(x1, pt[m][0]), y0 = minf(y0, pt[m][1]), y1 = maxf(y1, pt[m][1]);
        }
    }
    pt[m][0] = pt[0][0], pt[m][1] = pt[0][1];
    int X0 = (int)maxf(x0 - 1, 0), X1 = (int)minf(x1 + 2, (float)p->w), Y0 = (int)maxf(y0 - 1, 0), Y1 = (int)minf(y1 + 2, (float)p->h);
    for (int y = Y0; y < Y1; y++) {
        float py = y + 0.5f, reach = line + 1;
        int level[MOST], nl = 0;  // (only the pieces level with this row: the others change nothing in it)
        for (int i = 0; i < m; i++)
            if (minf(pt[i][1], pt[i + 1][1]) < py + reach && maxf(pt[i][1], pt[i + 1][1]) > py - reach) level[nl++] = i;
        for (int x = X0; x < X1; x++) {
            float px = x + 0.5f, d = reach * reach;
            bool in = false;
            for (int i = 0; i < nl; i++) {
                const float *s = pt[level[i]], *e = pt[level[i] + 1];
                float ax = px - s[0], ay = py - s[1], bx = e[0] - s[0], by = e[1] - s[1];
                float h = clampf((ax * bx + ay * by) / maxf(bx * bx + by * by, 1e-6f), 0, 1), ex = ax - bx * h, ey = ay - by * h;
                d = minf(d, ex * ex + ey * ey);
                if ((s[1] > py) != (e[1] > py) && ax < bx * ay / by) in = !in;
            }
            d = in ? -sqrtf(d) : sqrtf(d);
            float c = clampf(0.5f - d, 0, 1);
            if (c <= 0) continue;
            float f = line > 0 ? clampf(0.5f - (d + line), 0, 1) : 1, g = top + (bottom - top) * clampf((py - y0) / (y1 - y0), 0, 1);
            uint8_t *t = p->lin + (uint64_t)y * p->row + x * 2;
            float a0 = t[1] / 255.0f, a = c + a0 * (1 - c);
            t[0] = (uint8_t)lroundf(((edge * (1 - f) + g * f) * c + t[0] * a0 * (1 - c)) / maxf(a, 1e-6f));
            t[1] = (uint8_t)lroundf(a * 255);
        }
    }
}

// DualSense (PS5): the d-pad's four buttons and the face buttons high on the outside, the sticks low and inboard; the
// touchpad across the top, Create and Options beside it, the PS and mute buttons between the sticks. Two light shells
// over the dark middle, which shows down the inside of the grips. (The buttons' centres serve the DualShock 4's lines too)
static void ps5_drawn(Paint *p) {
    static const Curve bumper[] = {{146, 5, 165, 1.5f}, {186, 0, 197, 2}, {199, 9, 197, 14}, {170, 14, 146, 18}};
    static const Curve middle[] = {
        {289, 0, 391, 9}, {455, 95, 455, 256}, {434, 262, 429, 264}, {425, 265, 422, 258}, {410, 228, 397, 194}, {385, 153, 364, 154},
        {289, 158, 214, 154}, {193, 153, 181, 194}, {168, 228, 156, 258}, {153, 265, 149, 264}, {144, 262, 123, 256}, {123, 95, 187, 9},
    };
    static const Curve shell[] = {
        {219, 9, 221, 25}, {224, 44, 227, 62}, {231, 80, 217, 96}, {189, 128, 171, 176}, {161, 204, 147, 244}, {140, 268, 121, 257},
        {105, 247, 101, 228}, {97, 212, 98, 190}, {99, 112, 139, 16}, {141, 12, 146, 11}, {176, 4, 213, 3},
    };
    static const Curve shine[] = {  // the light along the shell's outer edge
        {170, 7, 145, 15}, {106, 110, 101, 190}, {100, 225, 111, 244}, {102, 205, 112, 148}, {122, 85, 149, 22}, {163, 13, 203, 6},
    };
    static const Curve pad[] = {
        {225, 4, 235, 3.5f}, {289, 0.5f, 343, 3.5f}, {353, 4, 354, 14}, {350, 38, 346, 64}, {343, 81, 328, 81}, {289, 82, 250, 81},
        {235, 81, 232, 64}, {228, 38, 224, 14},
    };
    static const Curve key[] = {  // the d-pad's key that points up, from its centre
        {-10, -11, -5, -11.5f}, {0, -12, 5, -11.5f}, {10, -11, 10, -6}, {10, -2, 10, 2}, {10, 4.5f, 7.5f, 7}, {5, 9.5f, 2.5f, 12},
        {0, 14, -2.5f, 12}, {-5, 9.5f, -7.5f, 7}, {-10, 4.5f, -10, 2}, {-10, -2, -10, -6},
    };
    static const float right[6] = {-1, 0, 0, 1, 2 * 289, 0};  // the right half: the left one's, mirrored about the middle
    for (int i = 0; i < 2; i++) paint_curves(p, CURVES(bumper), i ? right : NULL, 1.5f, DARK, CAP, BUTTON);
    paint_curves(p, CURVES(middle), NULL, 1.5f, DARK, 40, BUTTON);
    for (int i = 0; i < 2; i++) {
        paint_curves(p, CURVES(shell), i ? right : NULL, 1.5f, BEZEL, 205, 176);
        paint_curves(p, CURVES(shine), i ? right : NULL, 0, 0, 216, 192);
    }
    paint_curves(p, CURVES(pad), NULL, 1.5f, BEZEL, 205, 176);
    paint(p, circle(180, 81, 35), MARK), paint(p, circle(180, 81, 34), 188);  // the round fields under the buttons
    paint(p, circle(399, 83, 37), MARK), paint(p, circle(399, 83, 36), 188);
    for (int i = 0; i < 4; i++) {  // the d-pad's keys
        float dx = i == 2 ? -1 : i == 3 ? 1 : 0, dy = i == 0 ? -1 : i == 1 ? 1 : 0, x = 180 + dx * 18, y = 81 + dy * 18;
        paint_curves(p, CURVES(key), (float[6]){-dy, dx, -dx, -dy, x, y}, 1.3f, BEZEL, 212, 200);
        paint(p, seg(x + dx * 5, y + dy * 5, x + dx - dy * 3, y + dy + dx * 3, 1), CAP);
        paint(p, seg(x + dx * 5, y + dy * 5, x + dx + dy * 3, y + dy - dx * 3, 1), CAP);
    }
    static const float face[4][2] = {{399, 59}, {375, 83}, {423, 83}, {399, 107}};  // triangle, square, circle, cross
    for (int i = 0; i < 4; i++) {
        float x = face[i][0], y = face[i][1];
        paint(p, circle(x, y + 0.5f, 11.5f), BEZEL), paint(p, circle(x, y, 10.3f), 208);
        ps_symbol(p, x, y, i, BUTTON);
    }
    for (int i = 0; i < 2; i++) {  // the sticks
        float x = i ? 340 : 238;
        paint(p, circle(x, 112, 27), BEZEL), paint(p, circle(x, 112, 25.8f), SCREEN);
        paint(p, circle(x, 112, 22.5f), BUTTON), paint_ring(p, circle(x, 112, 20.5f), 1.2f, OUTLINE);
        paint(p, circle(x, 112, 18), DARK), paint(p, circle(x, 112, 16.5f), CAP), paint(p, circle(x, 112, 13), 66);
    }
    paint(p, seg(207, 18, 209, 26, 3.5f), BUTTON), paint(p, seg(371, 18, 369, 26, 3.5f), BUTTON);  // Create, Options
    for (int i = -1; i <= 1; i++) {
        paint(p, seg(206 + i * 3, 12, 205 + i * 5, 8, 0.9f), CAP);
        paint(p, seg(367, 10 + i * 2.5f, 377, 10 + i * 2.5f, 0.7f), CAP);
    }
    for (int r = 0; r < 2; r++)                                                             // the speaker
        for (int c = 0; c < 5 - r; c++) paint(p, circle(279 + c * 5 + r * 2.5f, 91 + r * 4.5f, 1.4f), BEZEL);
    paint(p, circle(289, 114, 6.5f), MARK);                                                 // PS (plain: no logo)
    paint(p, box(289, 131, 9, 2, 2), BEZEL);                                                // mute
}

static void ps5_front(Paint *p) {
    ps5_drawn(p);
}

// DualShock 4: rounder lobes than the DualSense's around the d-pad and the face buttons, slimmer grips; the light bar's
// line at the touchpad's top, Share and Options at its sides, the speaker under it, the PS button between the sticks.
// (The d-pad, the sticks and the face buttons sit where the DualSense drawing has them, so its lines, marks and
// close-ups serve both; Share and Options have lines of their own, k_tips_ps4)
static void ps4_drawn(Paint *p) {
    const Shape parts[] = {
        box(289, 82, 128, 66, 14),
        circle(180, 81, 60), circle(399, 83, 60),
        seg(162, 116, 146, 214, 38), seg(417, 116, 433, 214, 38),  // the grips
    };
    body_k(p, parts, 5, 26);
    for (int i = 0; i < 2; i++) {  // the round fields under the d-pad and the face buttons
        float x = i ? 399 : 180, y = i ? 83 : 81;
        paint(p, circle(x, y, 45), OUTLINE), paint(p, circle(x, y, 43.5f), BODY);
    }
    paint(p, box(289, 53, 55, 31, 6), OUTLINE), paint(p, box(289, 53, 53, 29, 5), PAD);  // the touchpad
    paint(p, box(289, 28.5f, 34, 1.3f, 1.2f), BODY);                                         // the light bar's line in it
    static const float dirs[4][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
    for (int i = 0; i < 4; i++) {  // the d-pad's keys, each with its point to the middle
        float dx = dirs[i][0], dy = dirs[i][1], x = 180 + dx * 20, y = 81 + dy * 20;
        paint(p, box(x, y, dx ? 9 : 8, dx ? 8 : 9, 2.5f), BUTTON);
        for (int k = 0; k < 6; k++) paint(p, box(x - dx * (8 + k), y - dy * (8 + k), dx ? 1 : 7 - k, dx ? 7 - k : 1, 0.5f), BUTTON);
        paint(p, seg(x + dx * 4, y + dy * 4, x - dy * 2.5f, y - dx * 2.5f, 0.8f), MARK);
        paint(p, seg(x + dx * 4, y + dy * 4, x + dy * 2.5f, y + dx * 2.5f, 0.8f), MARK);
    }
    for (int i = 0; i < 2; i++) {
        float x = i ? 340 : 238;
        paint(p, circle(x, 112, 27), OUTLINE), paint(p, circle(x, 112, 25.5f), BEZEL);
        pad_stick(p, x, 112, 22);
    }
    static const float face[4][2] = {{399, 59}, {375, 83}, {423, 83}, {399, 107}};  // triangle, square, circle, cross
    for (int i = 0; i < 4; i++) {
        paint(p, circle(face[i][0], face[i][1], 11), CAP), paint(p, circle(face[i][0], face[i][1], 9.5f), BUTTON);
        ps_symbol(p, face[i][0], face[i][1], i, MARK);
    }
    paint(p, box(224, 36, 3, 7, 3), BUTTON), paint(p, box(354, 36, 3, 7, 3), BUTTON);      // Share, Options
    for (int r = 0; r < 3; r++)                                                            // the speaker
        for (int c = 0; c < 4 + (r == 1); c++) paint(p, circle(283 - (r == 1) * 2 + c * 4, 91 + r * 3.6f, 1.1f), BEZEL);
    paint(p, circle(289, 118, 7.5f), OUTLINE), paint(p, circle(289, 118, 6), BUTTON);      // PS (plain: no logo)
}

static void ps4_front(Paint *p) {
    ps4_drawn(p);
}

// A controller from the top: its back edge between the shoulders, the bumper in front of the trigger on each side
static void pad_top(Paint *p, float lx, float rx, const char *b, const char *t, const char *rb, const char *rt) {
    paint(p, box(lx, 30, 40, 16, 10), DARK), paint(p, box(lx, 30, 38, 14, 9), CAP);
    paint(p, box(rx, 30, 40, 16, 10), DARK), paint(p, box(rx, 30, 38, 14, 9), CAP);
    const Shape parts[] = {box(288, 66, (rx - lx) / 2 + 52, 24, 22)};
    body(p, parts, 1);
    paint(p, box(lx, 48, 44, 8, 6), DARK), paint(p, box(lx, 48, 42, 6, 5), BUTTON);
    paint(p, box(rx, 48, 44, 8, 6), DARK), paint(p, box(rx, 48, 42, 6, 5), BUTTON);
    label(p, t, lx - 20, 27, 9, BODY), label(p, rt, rx + 20, 27, 9, BODY);  // (out of the way of the line's dot)
    label(p, b, lx, 66, 8, OUTLINE), label(p, rb, rx, 66, 8, OUTLINE);
    paint(p, box(288, 58, 9, 3.5f, 3), BUTTON);  // the USB port
}
static void xbox_top(Paint *p) {
    pad_top(p, 170, 406, "LB", "LT", "RB", "RT");
}
static void ps5_top(Paint *p) {
    static const Curve shell[] = {
        {147, 35, 168, 35}, {288, 34, 408, 35}, {429, 35, 431, 56}, {430, 64, 425, 74}, {420, 88, 402, 88}, {288, 91, 174, 88},
        {156, 88, 151, 74}, {146, 64, 145, 56},
    };
    static const Curve middle[] = {  // the dark part, around the shoulders
        {158, 39, 167, 39}, {288, 43, 409, 39}, {418, 39, 418, 47}, {418, 62, 412, 72}, {406, 82, 390, 82}, {288, 84.5f, 186, 82},
        {170, 82, 164, 72}, {158, 62, 158, 47},
    };
    static const Curve trigger[] = {
        {-38, 24, -35, 11}, {-33, 1.5f, -19, 1.5f}, {0, 1, 19, 1.5f}, {33, 1.5f, 35, 11}, {38, 24, 38, 42}, {0, 43, -38, 42},
    };
    static const Curve bumper[] = {
        {-42, 40, -37, 40}, {0, 39, 37, 40}, {42, 40, 42, 45}, {42, 53, 40, 62}, {37, 76, 24, 76.5f}, {0, 77, -24, 76.5f},
        {-37, 76, -40, 62}, {-42, 53, -42, 45},
    };
    paint_curves(p, CURVES(shell), NULL, 2, OUTLINE, 205, 180);
    paint_curves(p, CURVES(middle), NULL, 0, 0, 40, BUTTON);
    paint(p, box(288, 57, 11, 5, 5), OUTLINE), paint(p, box(288, 57, 9.5f, 3.5f, 3.5f), DARK);  // the USB port
    // The tips put a solid mark across the lower part of each trigger. Leave the label
    // above that mark and the bumper's below its own, clear of the Controls page dots too.
    for (int side = 0; side < 2; side++) {
        float x = side ? 369 : 207;
        const float at[6] = {1, 0, 0, 1, x, 0};
        paint_curves(p, CURVES(trigger), at, 1.5f, DARK, 74, 44);
        paint_curves(p, CURVES(bumper), at, 1.5f, DARK, 70, 48);
        label(p, side ? "R2" : "L2", x + (side ? 20 : -20), 11, 9, BODY);
        label(p, side ? "R1" : "L1", x, 66, 10, BODY);
    }
}

// ---- the Controls page's lines (PaAllControllerTipsNN_00.bflyt), moved to the device's buttons
// The callouts run from the labels to the buttons in pieces (straight, corner, end dot, the button's diamond), panes
// of the layout, laid out again for each device. The Xbox controller keeps the Switch's order (the left stick above the
// d-pad): its lines are stretched to its buttons, the diamonds sized to them. The Steam Deck and the DualSense have the
// d-pad high outside and the left stick low inside: the d-pad's label rises to the d-pad (it grows downward, to three
// lines) and the left stick's goes below it, its line coming up into the stick (on the Deck up the gap beside the
// trackpad). The face buttons' label rises to them (up to the Menu label); View, Menu, the right stick and, on the
// controllers, the shoulders (from the top drawing) on every page; on the horse and sand seal pages the left stick and
// d-pad too on the Xbox (the Deck-like ones keep the Switch's there for now). Each pane's translation, size, rotation
// and scale, as the layout gives them; `was` is its translation in the game's layout, checked first (another layout:
// nothing changes). Worked out against the drawings above (the targets' texels; the page draws the front drawing at
// 2/3, centred 10 below its middle).
typedef struct { const char *name; float was[2], t[2], size[2], rot, scale[2]; } PaneEdit;
static const PaneEdit k_tips_deck[] = {
    {"N_OpenY_00", {123, 27}, {123, 36}, {60, 60}, 0, {1, 1}},
    {"P_Line_39", {-62.5f, 0}, {-71.13f, 0}, {4.13f, 10}, 180, {1, 1}},
    {"Nt_TipsLineCircle_00", {-30.5f, 0}, {-39.13f, 0}, {64, 64}, 180, {1, 1}},
    {"P_Line_07", {-17.5f, 110}, {14.67f, 155}, {10, 10}, 90, {1, 1}},
    {"P_Line_08", {-17.5f, 105}, {14.67f, 34}, {116, 10}, 90, {1, 1}},
    {"P_Line_09", {-17.5f, 29}, {14.67f, 29}, {10, 10}, -90, {1, 1}},
    {"P_Line_13", {-22.5f, 29}, {9.67f, 29}, {63.67f, 10}, 0, {1, 1}},
    {"N_CrossKey_00", {-122, -15}, {-122, 40.27f}, {60, 60}, 0, {1, 1}},
    {"P_Line_15", {-64, 0}, {-72.73f, 0}, {4.73f, 10}, 180, {1, 1}},
    {"Nt_TipsLineCircle_03", {-32, 0}, {-40.73f, 0}, {64, 64}, 180, {1, 1}},
    {"P_Line_25", {-34, -82}, {-37.07f, -82}, {43.93f, 10}, 0, {1, 1}},
    {"P_Line_26", {-29, -82}, {-32.07f, -82}, {10, 10}, 0, {1, 1}},
    {"P_Line_86", {-29, -103}, {-32.07f, -96.87f}, {10, 10}, -90, {1, 1}},
    {"P_Line_87", {-29, -98}, {-32.07f, -91.87f}, {4.87f, 10}, -90, {1, 1}},
    {"P_Line_79", {-358, 211}, {-361.07f, 211}, {43.93f, 10}, 0, {1, 1}},
    {"P_Line_81", {-353, 211}, {-356.07f, 211}, {10, 10}, 0, {1, 1}},
    {"P_Line_82", {-353, 175}, {-356.07f, 181.13f}, {24.87f, 10}, -90, {1, 1}},
    {"P_Line_85", {-353, 170}, {-356.07f, 176.13f}, {10, 10}, -90, {1, 1}},
    {"P_Line_33", {-30, -3}, {-9.33f, -4.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_34", {-35, 14}, {-14.33f, 14}, {43.67f, 10}, 0, {1, 1}},
    {"P_Line_28", {-30, 2}, {-9.33f, 0.33f}, {8.67f, 10}, -90, {1, 1}},
    {"P_Line_51", {-30, 14}, {-9.33f, 14}, {10, 10}, 0, {1, 1}},
    {"P_Line_43", {-21, 0}, {-8.76f, 0}, {10, 10}, 180, {1, 1}},
    {"P_Line_44", {-26, 0}, {-13.76f, 0}, {28.24f, 10}, 0, {1, 1}},
    {"P_Line_101", {-13, 0}, {-0.76f, 0}, {10, 10}, 180, {1, 1}},
    {"P_Line_102", {-18, 0}, {-5.76f, 0}, {28.24f, 10}, 0, {1, 1}},
    {"W_Base_02", {-192, 52}, {-192, -59.73f}, {180, 65}, 0, {1, 1}},
    {"P_Line_00", {-11, 2}, {21.67f, 5}, {10, 10}, 90, {1, 1}},
    {"P_Line_01", {-11, 7}, {21.67f, 0}, {79.73f, 10}, 90, {1, 1}},
    {"P_Line_02", {-11, 27}, {21.67f, -84.73f}, {10, 10}, 0, {1, -1}},
    {"P_Line_03", {-52, 27}, {-52, -84.73f}, {10, 10}, 180, {1, 1}},
    {"P_Line_04", {-52, 32}, {-52, -79.73f}, {25, 10}, -90, {1, 1}},
    {"P_Line_05", {-52, 22}, {-52, -89.73f}, {25, 10}, 90, {1, 1}},
    {"P_Line_06", {-16, 27}, {16.67f, -84.73f}, {63.67f, 10}, 0, {1, 1}},
    {"P_Line_29", {-35, 17}, {-14.33f, 17}, {43.67f, 10}, 0, {1, 1}},
    {"P_Line_45", {-30, 17}, {-9.33f, 17}, {10, 10}, 0, {1, 1}},
    {"P_Line_49", {-30, 5}, {-9.33f, 3.33f}, {8.67f, 10}, -90, {1, 1}},
    {"P_Line_50", {-30, 0}, {-9.33f, -1.67f}, {10, 10}, -90, {1, 1}},
    {"T_Icon_16", {-215, 61}, {-215, -50.73f}, {36, 36}, 0, {1, 1}},
    {"T_Lstick_00", {-232, 61}, {-232, -50.73f}, {136, 22}, 0, {1, 1}},
    {"T_Lstick_01", {-204, 38}, {-204, -73.73f}, {157, 22}, 0, {1, 1}},
    {"P_Line_56", {-52, -2}, {-52, -9.73f}, {10, 10}, 180, {1, 1}},
    {"P_Line_57", {-52, 3}, {-52, -4.73f}, {51.73f, 10}, -90, {1, 1}},
    {"P_Line_67", {-52, -7}, {-52, -14.73f}, {36.27f, 10}, 90, {1, 1}},
    {"P_Line_88", {-16, -2}, {-5.07f, -9.73f}, {41.93f, 10}, 0, {1, 1}},
    {"P_Line_89", {-11, -2}, {-0.07f, -9.73f}, {10, 10}, 0, {1, 1}},
    {"P_Line_74", {-20, -9}, {0.67f, -10.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_75", {-20, -4}, {0.67f, -5.67f}, {8.67f, 10}, -90, {1, 1}},
    {"P_Line_76", {-20, 8}, {0.67f, 8}, {10, 10}, 0, {1, 1}},
    {"P_Line_77", {-25, 8}, {-4.33f, 8}, {43.67f, 10}, 0, {1, 1}},
    {"P_Line_78", {-32, -26}, {-19.76f, -26}, {28.24f, 10}, 0, {1, 1}},
    {"P_Line_84", {-27, -26}, {-14.76f, -26}, {10, 10}, 180, {1, 1}},
    {"P_Line_20", {-17.5f, 110}, {14.67f, 155}, {10, 10}, 90, {1, 1}},
    {"P_Line_21", {-17.5f, 105}, {14.67f, 34}, {116, 10}, 90, {1, 1}},
    {"P_Line_27", {-17.5f, 29}, {14.67f, 29}, {10, 10}, -90, {1, 1}},
    {"P_Line_98", {-22.5f, 29}, {9.67f, 29}, {63.67f, 10}, 0, {1, 1}},
    {"P_Line_99", {-34, -82}, {-37.07f, -82}, {43.93f, 10}, 0, {1, 1}},
    {"P_Line_100", {-29, -82}, {-32.07f, -82}, {10, 10}, 0, {1, 1}},
    {"P_Line_109", {-29, -103}, {-32.07f, -96.87f}, {10, 10}, -90, {1, 1}},
    {"P_Line_110", {-29, -98}, {-32.07f, -91.87f}, {4.87f, 10}, -90, {1, 1}},
    {"P_Line_113", {-358, 205}, {-361.07f, 205}, {43.93f, 10}, 0, {1, 1}},
    {"P_Line_115", {-353, 205}, {-356.07f, 205}, {10, 10}, 0, {1, 1}},
    {"P_Line_116", {-353, 175}, {-356.07f, 181.13f}, {18.87f, 10}, -90, {1, 1}},
    {"P_Line_117", {-353, 170}, {-356.07f, 176.13f}, {10, 10}, -90, {1, 1}},
    {"P_Line_118", {-30, -3}, {-9.33f, -4.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_119", {-35, 14}, {-14.33f, 14}, {43.67f, 10}, 0, {1, 1}},
    {"P_Line_123", {-30, 2}, {-9.33f, 0.33f}, {8.67f, 10}, -90, {1, 1}},
    {"P_Line_124", {-30, 14}, {-9.33f, 14}, {10, 10}, 0, {1, 1}},
    {"P_Line_125", {-21, 0}, {-8.76f, 0}, {10, 10}, 180, {1, 1}},
    {"P_Line_126", {-26, 0}, {-13.76f, 0}, {28.24f, 10}, 0, {1, 1}},
    {"N_OpenY_02", {123, 27}, {123, 36}, {60, 60}, 0, {1, 1}},
    {"P_Line_130", {-62.5f, 0}, {-71.13f, 0}, {4.13f, 10}, 180, {1, 1}},
    {"Nt_TipsLineCircle_04", {-30.5f, 0}, {-39.13f, 0}, {64, 64}, 180, {1, 1}},
    {"P_Line_134", {-37, -39}, {-45.73f, -39}, {22.27f, 10}, 0, {1, 1}},
    {"P_Line_139", {-32, -34}, {-40.73f, 32.87f}, {66.87f, 10}, 90, {1, 1}},
    {"Nt_TipsLineCircle_05", {-32, 0}, {-40.73f, 55.27f}, {44.8f, 44.8f}, -90, {1, 1}},
    {"P_Line_138", {-32, -39}, {-40.73f, -39}, {10, 10}, -90, {1, 1}},
    {"P_Line_38", {-11, -2}, {-0.07f, -9.73f}, {10, 10}, 0, {1, 1}},
    {"P_Line_52", {-16, -2}, {-5.07f, -9.73f}, {41.93f, 10}, 0, {1, 1}},
    {"P_Line_53", {-52, 3}, {-52, -4.73f}, {33.73f, 10}, -90, {1, 1}},
    {"P_Line_54", {-52, -2}, {-52, -9.73f}, {10, 10}, 180, {1, 1}},
    {"P_Line_55", {-52, -7}, {-52, -14.73f}, {18.27f, 10}, 90, {1, 1}},
    {"P_Line_24", {-20, -9}, {0.67f, -10.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_68", {-20, -4}, {0.67f, -5.67f}, {8.67f, 10}, -90, {1, 1}},
    {"P_Line_72", {-20, 8}, {0.67f, 8}, {10, 10}, 0, {1, 1}},
    {"P_Line_73", {-25, 8}, {-4.33f, 8}, {43.67f, 10}, 0, {1, 1}},
    {"N_Line_13", {142, 27}, {142, 36}, {30, 40}, 0, {-1, 1}},
    {"P_Line_58", {-43.5f, 0}, {-52.13f, 0}, {4.13f, 10}, 180, {1, 1}},
    {"Nt_TipsLineCircle_02", {-11.5f, 0}, {-20.13f, 0}, {64, 64}, 180, {1, 1}},
    {"P_Line_14", {-37, -44}, {-45.73f, -44}, {22.27f, 10}, 0, {1, 1}},
    {"P_Line_140", {-32, -39}, {-40.73f, 32.87f}, {71.87f, 10}, 90, {1, 1}},
    {"Nt_TipsLineCircle_01", {-32, 0}, {-40.73f, 55.27f}, {44.8f, 44.8f}, -90, {1, 1}},
    {"P_Line_141", {-32, -44}, {-40.73f, -44}, {10, 10}, -90, {1, 1}},
    {"P_Line_142", {-30, -3}, {-9.33f, -4.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_143", {-35, 14}, {-14.33f, 14}, {43.67f, 10}, 0, {1, 1}},
    {"P_Line_147", {-30, 2}, {-9.33f, 0.33f}, {8.67f, 10}, -90, {1, 1}},
    {"P_Line_148", {-30, 14}, {-9.33f, 14}, {10, 10}, 0, {1, 1}},
    {"P_Line_149", {-34, -86}, {-37.07f, -86}, {43.93f, 10}, 0, {1, 1}},
    {"P_Line_150", {-29, -86}, {-32.07f, -86}, {10, 10}, 0, {1, 1}},
    {"P_Line_154", {-29, -103}, {-32.07f, -96.87f}, {10, 10}, -90, {1, 1}},
    {"P_Line_155", {-29, -98}, {-32.07f, -91.87f}, {0.87f, 10}, -90, {1, 1}},
    {"P_Line_158", {-358, 187}, {-361.07f, 187}, {43.93f, 10}, 0, {1, 1}},
    {"P_Line_160", {-353, 187}, {-356.07f, 187}, {10, 10}, 0, {1, 1}},
    {"P_Line_161", {-353, 175}, {-356.07f, 181.13f}, {0.87f, 10}, -90, {1, 1}},
    {"P_Line_162", {-353, 170}, {-356.07f, 176.13f}, {10, 10}, -90, {1, 1}},
    {"P_Line_163", {-17.5f, 110}, {14.67f, 155}, {10, 10}, 90, {1, 1}},
    {"P_Line_164", {-17.5f, 105}, {14.67f, 34}, {116, 10}, 90, {1, 1}},
    {"P_Line_165", {-17.5f, 29}, {14.67f, 29}, {10, 10}, -90, {1, 1}},
    {"P_Line_169", {-22.5f, 29}, {9.67f, 29}, {63.67f, 10}, 0, {1, 1}},
};
static const PaneEdit k_tips_xbox[] = {
    {"N_OpenY_00", {123, 27}, {123, 28.86f}, {60, 60}, 0, {1, 1}},
    {"P_Line_39", {-62.5f, 0}, {5.31f, 0}, {77.31f, 10}, 0, {1, 1}},
    {"Nt_TipsLineCircle_00", {-30.5f, 0}, {46.62f, 0}, {82.61f, 82.61f}, 180, {1, 1}},
    {"P_Line_07", {-17.5f, 110}, {108.63f, 105.67f}, {10, 10}, 90, {1, 1}},
    {"P_Line_08", {-17.5f, 105}, {108.63f, 34}, {66.67f, 10}, 90, {1, 1}},
    {"P_Line_09", {-17.5f, 29}, {108.63f, 29}, {10, 10}, -90, {1, 1}},
    {"P_Line_13", {-22.5f, 29}, {103.63f, 29}, {157.63f, 10}, 0, {1, 1}},
    {"N_CrossKey_00", {-122, -15}, {-122, -12.68f}, {60, 60}, 0, {1, 1}},
    {"P_Line_15", {-64, 0}, {53.14f, 0}, {126.14f, 10}, 0, {1, 1}},
    {"Nt_TipsLineCircle_03", {-32, 0}, {85.82f, 0}, {65.36f, 65.36f}, 180, {1, 1}},
    {"P_Line_25", {-34, -82}, {84, -82}, {165, 10}, 0, {1, 1}},
    {"P_Line_26", {-29, -82}, {89, -82}, {10, 10}, 0, {1, 1}},
    {"P_Line_86", {-29, -103}, {89, -122.33f}, {10, 10}, -90, {1, 1}},
    {"P_Line_87", {-29, -98}, {89, -117.33f}, {30.33f, 10}, -90, {1, 1}},
    {"P_Line_79", {-358, 211}, {-239.33f, 211}, {165.67f, 10}, 0, {1, 1}},
    {"P_Line_81", {-353, 211}, {-234.33f, 211}, {10, 10}, 0, {1, 1}},
    {"P_Line_82", {-353, 175}, {-234.33f, 155.67f}, {50.33f, 10}, -90, {1, 1}},
    {"P_Line_85", {-353, 170}, {-234.33f, 150.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_33", {-30, -3}, {52.94f, -8.6f}, {10, 10}, -90, {1, 1}},
    {"P_Line_34", {-35, 14}, {47.94f, 14}, {110.94f, 10}, 0, {1, 1}},
    {"P_Line_28", {-30, 2}, {52.94f, 9}, {12.6f, 10}, 90, {1, 1}},
    {"P_Line_51", {-30, 14}, {52.94f, 14}, {10, 10}, 0, {1, 1}},
    {"P_Line_43", {-21, 0}, {68.94f, 0}, {10, 10}, 0, {1, 1}},
    {"P_Line_44", {-26, 0}, {63.94f, 0}, {110.94f, 10}, 0, {1, 1}},
    {"P_Line_101", {-13, 0}, {76.94f, 0}, {10, 10}, 0, {1, 1}},
    {"P_Line_102", {-18, 0}, {71.94f, 0}, {110.94f, 10}, 0, {1, 1}},
    {"P_Line_00", {-11, 2}, {70.64f, 3.86f}, {10, 10}, -90, {1, 1}},
    {"P_Line_01", {-11, 7}, {70.64f, 22}, {13.14f, 10}, 90, {1, 1}},
    {"P_Line_02", {-11, 27}, {70.64f, 27}, {10, 10}, 0, {1, 1}},
    {"P_Line_06", {-16, 27}, {65.64f, 27}, {117.64f, 10}, 0, {1, 1}},
    {"P_Line_29", {-35, 17}, {47.94f, 17}, {110.94f, 10}, 0, {1, 1}},
    {"P_Line_45", {-30, 17}, {52.94f, 17}, {10, 10}, 0, {1, 1}},
    {"P_Line_49", {-30, 5}, {52.94f, 12}, {12.6f, 10}, 90, {1, 1}},
    {"P_Line_50", {-30, 0}, {52.94f, -5.6f}, {10, 10}, -90, {1, 1}},
    {"P_Line_88", {-16, -2}, {65.64f, -2}, {117.64f, 10}, 0, {1, 1}},
    {"P_Line_89", {-11, -2}, {70.64f, -2}, {10, 10}, 0, {1, 1}},
    {"P_Line_74", {-20, -9}, {62.94f, -14.6f}, {10, 10}, -90, {1, 1}},
    {"P_Line_75", {-20, -4}, {62.94f, 3}, {12.6f, 10}, 90, {1, 1}},
    {"P_Line_76", {-20, 8}, {62.94f, 8}, {10, 10}, 0, {1, 1}},
    {"P_Line_77", {-25, 8}, {57.94f, 8}, {110.94f, 10}, 0, {1, 1}},
    {"P_Line_78", {-32, -26}, {57.94f, -26}, {110.94f, 10}, 0, {1, 1}},
    {"P_Line_84", {-27, -26}, {62.94f, -26}, {10, 10}, 0, {1, 1}},
    {"P_Line_20", {-17.5f, 110}, {108.63f, 105.67f}, {10, 10}, 90, {1, 1}},
    {"P_Line_21", {-17.5f, 105}, {108.63f, 34}, {66.67f, 10}, 90, {1, 1}},
    {"P_Line_27", {-17.5f, 29}, {108.63f, 29}, {10, 10}, -90, {1, 1}},
    {"P_Line_98", {-22.5f, 29}, {103.63f, 29}, {157.63f, 10}, 0, {1, 1}},
    {"P_Line_99", {-34, -82}, {84, -82}, {165, 10}, 0, {1, 1}},
    {"P_Line_100", {-29, -82}, {89, -82}, {10, 10}, 0, {1, 1}},
    {"P_Line_109", {-29, -103}, {89, -122.33f}, {10, 10}, -90, {1, 1}},
    {"P_Line_110", {-29, -98}, {89, -117.33f}, {30.33f, 10}, -90, {1, 1}},
    {"P_Line_113", {-358, 205}, {-239.33f, 205}, {165.67f, 10}, 0, {1, 1}},
    {"P_Line_115", {-353, 205}, {-234.33f, 205}, {10, 10}, 0, {1, 1}},
    {"P_Line_116", {-353, 175}, {-234.33f, 155.67f}, {44.33f, 10}, -90, {1, 1}},
    {"P_Line_117", {-353, 170}, {-234.33f, 150.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_118", {-30, -3}, {52.94f, -8.6f}, {10, 10}, -90, {1, 1}},
    {"P_Line_119", {-35, 14}, {47.94f, 14}, {110.94f, 10}, 0, {1, 1}},
    {"P_Line_123", {-30, 2}, {52.94f, 9}, {12.6f, 10}, 90, {1, 1}},
    {"P_Line_124", {-30, 14}, {52.94f, 14}, {10, 10}, 0, {1, 1}},
    {"P_Line_125", {-21, 0}, {68.94f, 0}, {10, 10}, 0, {1, 1}},
    {"P_Line_126", {-26, 0}, {63.94f, 0}, {110.94f, 10}, 0, {1, 1}},
    {"N_OpenY_02", {123, 27}, {123, 28.86f}, {60, 60}, 0, {1, 1}},
    {"P_Line_130", {-62.5f, 0}, {5.31f, 0}, {77.31f, 10}, 0, {1, 1}},
    {"Nt_TipsLineCircle_04", {-30.5f, 0}, {46.62f, 0}, {82.61f, 82.61f}, 180, {1, 1}},
    {"P_Line_134", {-37, -39}, {82.33f, -39}, {155.33f, 10}, 0, {1, 1}},
    {"P_Line_139", {-32, -34}, {85.82f, -30.36f}, {9.64f, 10}, 90, {1, 1}},
    {"Nt_TipsLineCircle_05", {-32, 0}, {85.82f, 2.32f}, {65.36f, 65.36f}, -90, {1, 1}},
    {"P_Line_138", {-32, -39}, {87.33f, -39}, {10, 10}, -90, {1, 1}},
    {"P_Line_38", {-11, -2}, {70.64f, -2}, {10, 10}, 0, {1, 1}},
    {"P_Line_52", {-16, -2}, {65.64f, -2}, {117.64f, 10}, 0, {1, 1}},
    {"P_Line_24", {-20, -9}, {62.94f, -14.6f}, {10, 10}, -90, {1, 1}},
    {"P_Line_68", {-20, -4}, {62.94f, 3}, {12.6f, 10}, 90, {1, 1}},
    {"P_Line_72", {-20, 8}, {62.94f, 8}, {10, 10}, 0, {1, 1}},
    {"P_Line_73", {-25, 8}, {57.94f, 8}, {110.94f, 10}, 0, {1, 1}},
    {"N_Line_13", {142, 27}, {142, 28.86f}, {30, 40}, 0, {-1, 1}},
    {"P_Line_58", {-43.5f, 0}, {24.31f, 0}, {77.31f, 10}, 0, {1, 1}},
    {"Nt_TipsLineCircle_02", {-11.5f, 0}, {65.62f, 0}, {82.61f, 82.61f}, 180, {1, 1}},
    {"P_Line_14", {-37, -44}, {82.33f, -44}, {155.33f, 10}, 0, {1, 1}},
    {"P_Line_140", {-32, -39}, {85.82f, -30.36f}, {14.64f, 10}, 90, {1, 1}},
    {"Nt_TipsLineCircle_01", {-32, 0}, {85.82f, 2.32f}, {65.36f, 65.36f}, -90, {1, 1}},
    {"P_Line_141", {-32, -44}, {87.33f, -44}, {10, 10}, -90, {1, 1}},
    {"P_Line_142", {-30, -3}, {52.94f, -8.6f}, {10, 10}, -90, {1, 1}},
    {"P_Line_143", {-35, 14}, {47.94f, 14}, {110.94f, 10}, 0, {1, 1}},
    {"P_Line_147", {-30, 2}, {52.94f, 9}, {12.6f, 10}, 90, {1, 1}},
    {"P_Line_148", {-30, 14}, {52.94f, 14}, {10, 10}, 0, {1, 1}},
    {"P_Line_149", {-34, -86}, {84, -86}, {165, 10}, 0, {1, 1}},
    {"P_Line_150", {-29, -86}, {89, -86}, {10, 10}, 0, {1, 1}},
    {"P_Line_154", {-29, -103}, {89, -122.33f}, {10, 10}, -90, {1, 1}},
    {"P_Line_155", {-29, -98}, {89, -117.33f}, {26.33f, 10}, -90, {1, 1}},
    {"P_Line_158", {-358, 187}, {-239.33f, 187}, {165.67f, 10}, 0, {1, 1}},
    {"P_Line_160", {-353, 187}, {-234.33f, 187}, {10, 10}, 0, {1, 1}},
    {"P_Line_161", {-353, 175}, {-234.33f, 155.67f}, {26.33f, 10}, -90, {1, 1}},
    {"P_Line_162", {-353, 170}, {-234.33f, 150.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_163", {-17.5f, 110}, {108.63f, 105.67f}, {10, 10}, 90, {1, 1}},
    {"P_Line_164", {-17.5f, 105}, {108.63f, 34}, {66.67f, 10}, 90, {1, 1}},
    {"P_Line_165", {-17.5f, 29}, {108.63f, 29}, {10, 10}, -90, {1, 1}},
    {"P_Line_169", {-22.5f, 29}, {103.63f, 29}, {157.63f, 10}, 0, {1, 1}},
    {"T_AX_00", {228, 41}, {228, 42.86f}, {136, 22}, 0, {1, 1}},
    {"T_A_02", {228, 41}, {228, 42.86f}, {136, 22}, 0, {1, 1}},
    {"T_BX_02", {228, 13}, {228, 14.86f}, {136, 22}, 0, {1, 1}},
    {"T_B_02", {228, 13}, {228, 14.86f}, {136, 22}, 0, {1, 1}},
    {"T_IconXB_09", {215, 41}, {215, 42.86f}, {36, 36}, 0, {1, 1}},
    {"T_IconXB_10", {215, 13}, {215, 14.86f}, {36, 36}, 0, {1, 1}},
    {"T_Icon_25", {215, 41}, {215, 42.86f}, {36, 36}, 0, {1, 1}},
    {"T_Icon_26", {215, 13}, {215, 14.86f}, {36, 36}, 0, {1, 1}},
};
static const PaneEdit k_tips_ps5[] = {
    {"N_OpenY_00", {123, 27}, {123, 30.67f}, {60, 60}, 0, {1, 1}},
    {"P_Line_39", {-62.5f, 0}, {9, 0}, {76, 10}, 0, {1, 1}},
    {"Nt_TipsLineCircle_00", {-30.5f, 0}, {49, 0}, {80, 80}, 180, {1, 1}},
    {"P_Line_07", {-17.5f, 110}, {101.13f, 137.83f}, {10, 10}, 90, {1, 1}},
    {"P_Line_08", {-17.5f, 105}, {101.13f, 34}, {98.83f, 10}, 90, {1, 1}},
    {"P_Line_09", {-17.5f, 29}, {101.13f, 29}, {10, 10}, -90, {1, 1}},
    {"P_Line_13", {-22.5f, 29}, {96.13f, 29}, {150.13f, 10}, 0, {1, 1}},
    {"N_CrossKey_00", {-122, -15}, {-122, 30.67f}, {60, 60}, 0, {1, 1}},
    {"P_Line_15", {-64, 0}, {17, 0}, {85, 10}, 0, {1, 1}},
    {"Nt_TipsLineCircle_03", {-32, 0}, {50, 0}, {66, 66}, 180, {1, 1}},
    {"P_Line_25", {-34, -82}, {49.33f, -82}, {130.33f, 10}, 0, {1, 1}},
    {"P_Line_26", {-29, -82}, {54.33f, -82}, {10, 10}, 0, {1, 1}},
    {"P_Line_86", {-29, -103}, {54.33f, -92.33f}, {10, 10}, -90, {1, 1}},
    {"P_Line_87", {-29, -98}, {54.33f, -87.33f}, {0.33f, 10}, -90, {1, 1}},
    {"P_Line_79", {-358, 211}, {-273.33f, 211}, {131.67f, 10}, 0, {1, 1}},
    {"P_Line_81", {-353, 211}, {-268.33f, 211}, {10, 10}, 0, {1, 1}},
    {"P_Line_82", {-353, 175}, {-268.33f, 185.67f}, {20.33f, 10}, -90, {1, 1}},
    {"P_Line_85", {-353, 170}, {-268.33f, 180.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_33", {-30, -3}, {77.63f, -8.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_34", {-35, 14}, {72.63f, 14}, {130.63f, 10}, 0, {1, 1}},
    {"P_Line_28", {-30, 2}, {77.63f, -3.67f}, {12.67f, 10}, -90, {1, 1}},
    {"P_Line_51", {-30, 14}, {77.63f, 14}, {10, 10}, 0, {1, 1}},
    {"P_Line_43", {-21, 0}, {86.07f, 0}, {10, 10}, 180, {1, 1}},
    {"P_Line_44", {-26, 0}, {81.07f, 0}, {123.07f, 10}, 0, {1, 1}},
    {"P_Line_101", {-13, 0}, {94.44f, 0}, {10, 10}, 180, {1, 1}},
    {"P_Line_102", {-18, 0}, {89.44f, 0}, {123.44f, 10}, 0, {1, 1}},
    {"W_Base_02", {-192, 52}, {-192, -69.33f}, {180, 65}, 0, {1, 1}},
    {"P_Line_00", {-11, 2}, {109.67f, -13.67f}, {10, 10}, 90, {1, 1}},
    {"P_Line_01", {-11, 7}, {109.67f, -18.67f}, {70.67f, 10}, 90, {1, 1}},
    {"P_Line_02", {-11, 27}, {109.67f, -94.33f}, {10, 10}, 0, {1, -1}},
    {"P_Line_03", {-52, 27}, {-52, -94.33f}, {10, 10}, 180, {1, 1}},
    {"P_Line_04", {-52, 32}, {-52, -89.33f}, {25, 10}, -90, {1, 1}},
    {"P_Line_05", {-52, 22}, {-52, -99.33f}, {25, 10}, 90, {1, 1}},
    {"P_Line_06", {-16, 27}, {104.67f, -94.33f}, {151.67f, 10}, 0, {1, 1}},
    {"P_Line_29", {-35, 17}, {73, 17}, {131, 10}, 0, {1, 1}},
    {"P_Line_45", {-30, 17}, {78, 17}, {10, 10}, 0, {1, 1}},
    {"P_Line_49", {-30, 5}, {78, -0.67f}, {12.67f, 10}, -90, {1, 1}},
    {"P_Line_50", {-30, 0}, {78, -5.67f}, {10, 10}, -90, {1, 1}},
    {"T_Icon_16", {-215, 61}, {-215, -60.33f}, {36, 36}, 0, {1, 1}},
    {"T_Lstick_00", {-232, 61}, {-232, -60.33f}, {136, 22}, 0, {1, 1}},
    {"T_Lstick_01", {-204, 38}, {-204, -83.33f}, {157, 22}, 0, {1, 1}},
    {"P_Line_56", {-52, -2}, {-52, -46.97f}, {10, 10}, 180, {1, 1}},
    {"P_Line_57", {-52, 3}, {-52, -41.97f}, {88.97f, 10}, -90, {1, 1}},
    {"P_Line_67", {-52, -7}, {-52, -51.97f}, {0.97f, 10}, 270, {1, 1}},
    {"P_Line_88", {-16, -2}, {72.33f, -46.97f}, {119.33f, 10}, 0, {1, 1}},
    {"P_Line_89", {-11, -2}, {77.33f, -46.97f}, {10, 10}, 0, {1, 1}},
    {"P_Line_74", {-20, -9}, {88, -14.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_75", {-20, -4}, {88, -9.67f}, {12.67f, 10}, -90, {1, 1}},
    {"P_Line_76", {-20, 8}, {88, 8}, {10, 10}, 0, {1, 1}},
    {"P_Line_77", {-25, 8}, {83, 8}, {131, 10}, 0, {1, 1}},
    {"P_Line_78", {-32, -26}, {75.44f, -26}, {123.44f, 10}, 0, {1, 1}},
    {"P_Line_84", {-27, -26}, {80.44f, -26}, {10, 10}, 180, {1, 1}},
    {"P_Line_20", {-17.5f, 110}, {101.13f, 137.83f}, {10, 10}, 90, {1, 1}},
    {"P_Line_21", {-17.5f, 105}, {101.13f, 34}, {98.83f, 10}, 90, {1, 1}},
    {"P_Line_27", {-17.5f, 29}, {101.13f, 29}, {10, 10}, -90, {1, 1}},
    {"P_Line_98", {-22.5f, 29}, {96.13f, 29}, {150.13f, 10}, 0, {1, 1}},
    {"P_Line_99", {-34, -82}, {49.33f, -82}, {130.33f, 10}, 0, {1, 1}},
    {"P_Line_100", {-29, -82}, {54.33f, -82}, {10, 10}, 0, {1, 1}},
    {"P_Line_109", {-29, -103}, {54.33f, -92.33f}, {10, 10}, -90, {1, 1}},
    {"P_Line_110", {-29, -98}, {54.33f, -87.33f}, {0.33f, 10}, -90, {1, 1}},
    {"P_Line_113", {-358, 205}, {-273.33f, 205}, {131.67f, 10}, 0, {1, 1}},
    {"P_Line_115", {-353, 205}, {-268.33f, 205}, {10, 10}, 0, {1, 1}},
    {"P_Line_116", {-353, 175}, {-268.33f, 185.67f}, {14.33f, 10}, -90, {1, 1}},
    {"P_Line_117", {-353, 170}, {-268.33f, 180.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_118", {-30, -3}, {77.63f, -8.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_119", {-35, 14}, {72.63f, 14}, {130.63f, 10}, 0, {1, 1}},
    {"P_Line_123", {-30, 2}, {77.63f, -3.67f}, {12.67f, 10}, -90, {1, 1}},
    {"P_Line_124", {-30, 14}, {77.63f, 14}, {10, 10}, 0, {1, 1}},
    {"P_Line_125", {-21, 0}, {86.07f, 0}, {10, 10}, 180, {1, 1}},
    {"P_Line_126", {-26, 0}, {81.07f, 0}, {123.07f, 10}, 0, {1, 1}},
    {"N_OpenY_02", {123, 27}, {123, 30.67f}, {60, 60}, 0, {1, 1}},
    {"P_Line_130", {-62.5f, 0}, {9, 0}, {76, 10}, 0, {1, 1}},
    {"Nt_TipsLineCircle_04", {-30.5f, 0}, {49, 0}, {80, 80}, 180, {1, 1}},
    {"P_Line_134", {-37, -39}, {45, -39}, {113, 10}, 0, {1, 1}},
    {"P_Line_139", {-32, -34}, {50, 2.67f}, {36.67f, 10}, 90, {1, 1}},
    {"Nt_TipsLineCircle_05", {-32, 0}, {50, 35.67f}, {66, 66}, -90, {1, 1}},
    {"P_Line_138", {-32, -39}, {50, -39}, {10, 10}, -90, {1, 1}},
    {"P_Line_38", {-11, -2}, {77.33f, -46.97f}, {10, 10}, 0, {1, 1}},
    {"P_Line_52", {-16, -2}, {72.33f, -46.97f}, {119.33f, 10}, 0, {1, 1}},
    {"P_Line_53", {-52, 3}, {-52, -41.97f}, {70.97f, 10}, -90, {1, 1}},
    {"P_Line_54", {-52, -2}, {-52, -46.97f}, {10, 10}, 180, {1, 1}},
    {"P_Line_55", {-52, -7}, {-52, -51.97f}, {18.97f, 10}, 270, {1, 1}},
    {"P_Line_24", {-20, -9}, {88, -14.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_68", {-20, -4}, {88, -9.67f}, {12.67f, 10}, -90, {1, 1}},
    {"P_Line_72", {-20, 8}, {88, 8}, {10, 10}, 0, {1, 1}},
    {"P_Line_73", {-25, 8}, {83, 8}, {131, 10}, 0, {1, 1}},
    {"N_Line_13", {142, 27}, {142, 30.67f}, {30, 40}, 0, {-1, 1}},
    {"P_Line_58", {-43.5f, 0}, {28, 0}, {76, 10}, 0, {1, 1}},
    {"Nt_TipsLineCircle_02", {-11.5f, 0}, {68, 0}, {80, 80}, 180, {1, 1}},
    {"P_Line_14", {-37, -44}, {45, -44}, {113, 10}, 0, {1, 1}},
    {"P_Line_140", {-32, -39}, {50, 2.67f}, {41.67f, 10}, 90, {1, 1}},
    {"Nt_TipsLineCircle_01", {-32, 0}, {50, 35.67f}, {66, 66}, -90, {1, 1}},
    {"P_Line_141", {-32, -44}, {50, -44}, {10, 10}, -90, {1, 1}},
    {"P_Line_142", {-30, -3}, {77.63f, -8.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_143", {-35, 14}, {72.63f, 14}, {130.63f, 10}, 0, {1, 1}},
    {"P_Line_147", {-30, 2}, {77.63f, -3.67f}, {12.67f, 10}, -90, {1, 1}},
    {"P_Line_148", {-30, 14}, {77.63f, 14}, {10, 10}, 0, {1, 1}},
    {"P_Line_149", {-34, -86}, {49.33f, -86}, {130.33f, 10}, 0, {1, 1}},
    {"P_Line_150", {-29, -86}, {54.33f, -86}, {10, 10}, 0, {1, 1}},
    {"P_Line_154", {-29, -103}, {54.33f, -92.33f}, {10, 10}, -90, {1, 1}},
    {"P_Line_155", {-29, -98}, {54.33f, -87.33f}, {3.67f, 10}, 90, {1, 1}},
    {"P_Line_158", {-358, 187}, {-273.33f, 187}, {131.67f, 10}, 0, {1, 1}},
    {"P_Line_160", {-353, 187}, {-268.33f, 187}, {10, 10}, 0, {1, 1}},
    {"P_Line_161", {-353, 175}, {-268.33f, 185.67f}, {3.67f, 10}, 90, {1, 1}},
    {"P_Line_162", {-353, 170}, {-268.33f, 180.67f}, {10, 10}, -90, {1, 1}},
    {"P_Line_163", {-17.5f, 110}, {101.13f, 137.83f}, {10, 10}, 90, {1, 1}},
    {"P_Line_164", {-17.5f, 105}, {101.13f, 34}, {98.83f, 10}, 90, {1, 1}},
    {"P_Line_165", {-17.5f, 29}, {101.13f, 29}, {10, 10}, -90, {1, 1}},
    {"P_Line_169", {-22.5f, 29}, {96.13f, 29}, {150.13f, 10}, 0, {1, 1}},
};
// The DualShock 4 has its buttons where the DualSense drawing has them, but for Share and Options, 16 texels further in
// and 14 down: their two lines on every page, instead of the ones above.
static const PaneEdit k_tips_ps4[] = {
    {"P_Line_25", {-34, -82}, {60, -82}, {141, 10}, 0, {1, 1}},
    {"P_Line_26", {-29, -82}, {65, -82}, {10, 10}, 0, {1, 1}},
    {"P_Line_87", {-29, -98}, {65, -96.66f}, {9.66f, 10}, -90, {1, 1}},
    {"P_Line_86", {-29, -103}, {65, -101.66f}, {10, 10}, -90, {1, 1}},
    {"P_Line_79", {-358, 211}, {-262.66f, 211}, {142.34f, 10}, 0, {1, 1}},
    {"P_Line_81", {-353, 211}, {-257.66f, 211}, {10, 10}, 0, {1, 1}},
    {"P_Line_82", {-353, 175}, {-257.66f, 176.34f}, {29.66f, 10}, -90, {1, 1}},
    {"P_Line_85", {-353, 170}, {-257.66f, 171.34f}, {10, 10}, -90, {1, 1}},
    {"P_Line_99", {-34, -82}, {60, -82}, {141, 10}, 0, {1, 1}},
    {"P_Line_100", {-29, -82}, {65, -82}, {10, 10}, 0, {1, 1}},
    {"P_Line_110", {-29, -98}, {65, -96.66f}, {9.66f, 10}, -90, {1, 1}},
    {"P_Line_109", {-29, -103}, {65, -101.66f}, {10, 10}, -90, {1, 1}},
    {"P_Line_113", {-358, 205}, {-262.66f, 205}, {142.34f, 10}, 0, {1, 1}},
    {"P_Line_115", {-353, 205}, {-257.66f, 205}, {10, 10}, 0, {1, 1}},
    {"P_Line_116", {-353, 175}, {-257.66f, 176.34f}, {23.66f, 10}, -90, {1, 1}},
    {"P_Line_117", {-353, 170}, {-257.66f, 171.34f}, {10, 10}, -90, {1, 1}},
    {"P_Line_149", {-34, -86}, {60, -86}, {141, 10}, 0, {1, 1}},
    {"P_Line_150", {-29, -86}, {65, -86}, {10, 10}, 0, {1, 1}},
    {"P_Line_155", {-29, -98}, {65, -96.66f}, {5.66f, 10}, -90, {1, 1}},
    {"P_Line_154", {-29, -103}, {65, -101.66f}, {10, 10}, -90, {1, 1}},
    {"P_Line_158", {-358, 187}, {-262.66f, 187}, {142.34f, 10}, 0, {1, 1}},
    {"P_Line_160", {-353, 187}, {-257.66f, 187}, {10, 10}, 0, {1, 1}},
    {"P_Line_161", {-353, 175}, {-257.66f, 176.34f}, {5.66f, 10}, -90, {1, 1}},
    {"P_Line_162", {-353, 170}, {-257.66f, 171.34f}, {10, 10}, -90, {1, 1}},
};
static const struct { const PaneEdit *e; size_t n; } k_tips[HW_DEVICE_COUNT] = {
    {k_tips_deck, sizeof k_tips_deck / sizeof *k_tips_deck},
    {k_tips_xbox, sizeof k_tips_xbox / sizeof *k_tips_xbox},
    {k_tips_ps5, sizeof k_tips_ps5 / sizeof *k_tips_ps5},
    {k_tips_ps5, sizeof k_tips_ps5 / sizeof *k_tips_ps5},
};

// ---- the tips' marks (PaMessageTipsDrcImageNN_00.bflyt): the blue glow, the dot, the shoulder's window and the
// stick's arrows of each button the tip shows, moved onto the device's close-ups (k_tips_crop below). Each group's
// marks keep their places around the button, scaled by its size to the Switch's; the shoulders' windows take the
// trigger's and the bumper's size. Worked out from the buttons' places in the drawings and the crops.
static const PaneEdit k_marks_deck[] = {
    {"P_ZL_00", {-10, 18}, {0, 15.72f}, {144.14f, 45.86f}, 0, {0.8f, 0.8f}},
    {"P_Color_11", {-9, 17}, {0, 15.72f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_L_00", {-13, -3}, {0, -5.24f}, {157.24f, 31.45f}, 0, {0.8f, 0.8f}},
    {"P_Color_13", {-13, -3}, {0, -5.24f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_ZR_00", {10, 18}, {0, 15.72f}, {-144.14f, 45.86f}, 0, {0.8f, 0.8f}},
    {"P_Color_12", {9, 17}, {0, 15.72f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_R_00", {13, -3}, {0, -5.24f}, {-157.24f, 31.45f}, 0, {0.8f, 0.8f}},
    {"P_Color_23", {13, -3}, {0, -5.24f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_Color_01", {13.5f, 9.5f}, {34.08f, -15.66f}, {64, 64}, 0, {0.86f, 0.86f}},
    {"P_Point_00", {13.5f, 9.5f}, {34.08f, -15.66f}, {16, 16}, 0, {0.64f, 0.64f}},
    {"P_Color_15", {-0.5f, -4}, {22.11f, -27.64f}, {64, 64}, 0, {0.86f, 0.86f}},
    {"P_Point_01", {-0.5f, -4}, {22.11f, -27.64f}, {16, 16}, 0, {0.64f, 0.64f}},
    {"P_Color_25", {-0.5f, 23}, {22.11f, -3.68f}, {64, 64}, 0, {0.86f, 0.86f}},
    {"P_Point_02", {-0.5f, 23}, {22.11f, -3.68f}, {16, 16}, 0, {0.64f, 0.64f}},
    {"P_Color_26", {-15, 9.5f}, {10.13f, -15.66f}, {64, 64}, 0, {0.86f, 0.86f}},
    {"P_Point_03", {-15, 9.5f}, {10.13f, -15.66f}, {16, 16}, 0, {0.64f, 0.64f}},
    {"P_Color_00", {-19, 37.2f}, {-8.29f, 5.53f}, {64, 64}, 0, {0.59f, 0.59f}},
    {"Nt_ControllerNNPlus_00", {-19, 37.2f}, {-8.29f, 5.53f}, {19, 19}, 0, {0.49f, 0.49f}},
    {"P_Color_02", {18.5f, 37.2f}, {8.14f, 5.43f}, {64, 64}, 0, {0.58f, 0.58f}},
    {"Nt_ControllerNNMinus_00", {18.5f, 37.2f}, {8.14f, 5.43f}, {19, 19}, 0, {0.48f, 0.48f}},
    {"P_Point_16", {0.5f, -27.5f}, {-21.71f, -5.88f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"P_Point_17", {0.5f, -54.5f}, {-21.71f, -24.88f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"P_Point_18", {-13.5f, -41}, {-31.21f, -15.38f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"P_Point_19", {14.5f, -41}, {-12.21f, -15.38f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"P_Point_08", {0.5f, -27.5f}, {-21.71f, -5.88f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"P_Color_03", {0.5f, -27.5f}, {-21.71f, -5.88f}, {64, 64}, 0, {0.7f, 0.7f}},
    {"P_Color_20", {0.5f, -54.5f}, {-21.71f, -24.88f}, {64, 64}, 0, {0.7f, 0.7f}},
    {"P_Point_09", {0.5f, -54.5f}, {-21.71f, -24.88f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"P_Color_21", {-13.5f, -41}, {-31.21f, -15.38f}, {64, 64}, 0, {0.7f, 0.7f}},
    {"P_Point_10", {-13.5f, -41}, {-31.21f, -15.38f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"P_Color_27", {14.5f, -41}, {-12.21f, -15.38f}, {64, 64}, 0, {0.7f, 0.7f}},
    {"P_Point_11", {14.5f, -41}, {-12.21f, -15.38f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"P_Point_12", {0.5f, -27.5f}, {-21.71f, -5.88f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"P_Point_13", {0.5f, -54.5f}, {-21.71f, -24.88f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"P_Point_14", {-13.5f, -41}, {-31.21f, -15.38f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"P_Point_15", {14.5f, -41}, {-12.21f, -15.38f}, {16, 16}, 0, {0.52f, 0.52f}},
    {"N_Center_02", {0, 9.5f}, {31.67f, -25.33f}, {30, 40}, 90, {0.97f, 0.97f}},
    {"P_Color_07", {0, 9.5f}, {31.67f, -25.33f}, {84, 84}, 0, {0.77f, 0.77f}},
    {"N_Center_03", {0, 9.5f}, {31.67f, -25.33f}, {30, 40}, -90, {0.97f, 0.97f}},
    {"P_Color_04", {0, 9.5f}, {31.67f, -25.33f}, {84, 84}, 0, {0.77f, 0.77f}},
    {"N_Center_04", {0, 9.5f}, {31.67f, -25.33f}, {30, 40}, 180, {0.97f, 0.97f}},
    {"P_Color_06", {0, 9.5f}, {31.67f, -25.33f}, {84, 84}, 0, {0.77f, 0.77f}},
    {"N_Center_05", {0, 9.5f}, {31.67f, -25.33f}, {30, 40}, 0, {0.97f, 0.97f}},
    {"P_Color_05", {0, 9.5f}, {31.67f, -25.33f}, {84, 84}, 0, {0.77f, 0.77f}},
    {"N_Center_06", {0, 9.5f}, {31.67f, -25.33f}, {30, 40}, 90, {0.97f, 0.97f}},
    {"P_Color_24", {0, 9.5f}, {31.67f, -25.33f}, {84, 84}, 0, {0.77f, 0.77f}},
    {"N_Center_01", {0, 9.5f}, {31.67f, -25.33f}, {30, 40}, 0, {0.97f, 0.97f}},
    {"P_Color_22", {0, 9.5f}, {31.67f, -25.33f}, {84, 84}, 0, {0.77f, 0.77f}},
    {"P_Point_06", {0, 9.5f}, {31.67f, -25.33f}, {24, 24}, 0, {0.58f, 0.58f}},
    {"N_ArrowPos_01", {0, 24}, {31.67f, -11.27f}, {79, 63}, 0, {0.97f, 0.97f}},
    {"N_Center_11", {-1, -41}, {-32.24f, -25.79f}, {30, 40}, 90, {0.98f, 0.98f}},
    {"P_Color_09", {-1, -41}, {-32.24f, -25.79f}, {84, 84}, 0, {0.79f, 0.79f}},
    {"P_Color_19", {-1, -41}, {-32.24f, -25.79f}, {84, 84}, 0, {0.79f, 0.79f}},
    {"N_Center_10", {-1, -41}, {-32.24f, -25.79f}, {30, 40}, 90, {0.98f, 0.98f}},
    {"N_Center_09", {-1, -41}, {-32.24f, -25.79f}, {30, 40}, 0, {0.98f, 0.98f}},
    {"P_Color_17", {-1, -41}, {-32.24f, -25.79f}, {84, 84}, 0, {0.79f, 0.79f}},
    {"N_Center_08", {-1, -41}, {-32.24f, -25.79f}, {30, 40}, 0, {0.98f, 0.98f}},
    {"P_Color_14", {-1, -41}, {-32.24f, -25.79f}, {84, 84}, 0, {0.79f, 0.79f}},
    {"N_Center_07", {-1, -41}, {-32.24f, -25.79f}, {30, 40}, 90, {0.98f, 0.98f}},
    {"P_Color_08", {-1, -41}, {-32.24f, -25.79f}, {84, 84}, 0, {0.79f, 0.79f}},
    {"N_Center_00", {-1, -41}, {-32.24f, -25.79f}, {30, 40}, 0, {0.98f, 0.98f}},
    {"P_Color_18", {-1, -41}, {-32.24f, -25.79f}, {84, 84}, 0, {0.79f, 0.79f}},
    {"P_Point_07", {-1, -41}, {-32.24f, -25.79f}, {24, 24}, 0, {0.59f, 0.59f}},
    {"N_ArrowPos_00", {-1, -26.5f}, {-32.24f, -11.58f}, {79, 63}, 0, {0.98f, 0.98f}},
    {"P_Color_16", {0, 9.5f}, {31.67f, -25.33f}, {84, 84}, 0, {0.77f, 0.77f}},
    {"P_Color_10", {-1, -41}, {-32.24f, -25.79f}, {84, 84}, 0, {0.79f, 0.79f}},
};
static const PaneEdit k_marks_xbox[] = {
    {"P_ZL_00", {-10, 18}, {0, 16.29f}, {135.71f, 54.29f}, 0, {0.8f, 0.8f}},
    {"P_Color_11", {-9, 17}, {0, 16.29f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_L_00", {-13, -3}, {0, -8.14f}, {149.29f, 32.57f}, 0, {0.8f, 0.8f}},
    {"P_Color_13", {-13, -3}, {0, -8.14f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_ZR_00", {10, 18}, {0, 16.29f}, {-135.71f, 54.29f}, 0, {0.8f, 0.8f}},
    {"P_Color_12", {9, 17}, {0, 16.29f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_R_00", {13, -3}, {0, -8.14f}, {-149.29f, 32.57f}, 0, {0.8f, 0.8f}},
    {"P_Color_23", {13, -3}, {0, -8.14f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_Color_01", {13.5f, 9.5f}, {40.1f, 1.94f}, {64, 64}, 0, {0.97f, 0.97f}},
    {"P_Point_00", {13.5f, 9.5f}, {40.1f, 1.94f}, {16, 16}, 0, {0.72f, 0.72f}},
    {"P_Color_15", {-0.5f, -4}, {22.64f, -15.52f}, {64, 64}, 0, {0.97f, 0.97f}},
    {"P_Point_01", {-0.5f, -4}, {22.64f, -15.52f}, {16, 16}, 0, {0.72f, 0.72f}},
    {"P_Color_25", {-0.5f, 23}, {22.64f, 19.4f}, {64, 64}, 0, {0.97f, 0.97f}},
    {"P_Point_02", {-0.5f, 23}, {22.64f, 19.4f}, {16, 16}, 0, {0.72f, 0.72f}},
    {"P_Color_26", {-15, 9.5f}, {5.17f, 1.94f}, {64, 64}, 0, {0.97f, 0.97f}},
    {"P_Point_03", {-15, 9.5f}, {5.17f, 1.94f}, {16, 16}, 0, {0.72f, 0.72f}},
    {"P_Color_00", {-19, 37.2f}, {-31.05f, 5.17f}, {64, 64}, 0, {0.52f, 0.52f}},
    {"Nt_ControllerNNPlus_00", {-19, 37.2f}, {-31.05f, 5.17f}, {19, 19}, 0, {0.43f, 0.43f}},
    {"P_Color_02", {18.5f, 37.2f}, {28.92f, 4.31f}, {64, 64}, 0, {0.49f, 0.49f}},
    {"Nt_ControllerNNMinus_00", {18.5f, 37.2f}, {28.92f, 4.31f}, {19, 19}, 0, {0.41f, 0.41f}},
    {"P_Point_16", {0.5f, -27.5f}, {14.77f, -30.15f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"P_Point_17", {0.5f, -54.5f}, {14.77f, -43.69f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"P_Point_18", {-13.5f, -41}, {8, -36.92f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"P_Point_19", {14.5f, -41}, {21.54f, -36.92f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"P_Point_08", {0.5f, -27.5f}, {14.77f, -30.15f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"P_Color_03", {0.5f, -27.5f}, {14.77f, -30.15f}, {64, 64}, 0, {0.62f, 0.62f}},
    {"P_Color_20", {0.5f, -54.5f}, {14.77f, -43.69f}, {64, 64}, 0, {0.62f, 0.62f}},
    {"P_Point_09", {0.5f, -54.5f}, {14.77f, -43.69f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"P_Color_21", {-13.5f, -41}, {8, -36.92f}, {64, 64}, 0, {0.62f, 0.62f}},
    {"P_Point_10", {-13.5f, -41}, {8, -36.92f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"P_Color_27", {14.5f, -41}, {21.54f, -36.92f}, {64, 64}, 0, {0.62f, 0.62f}},
    {"P_Point_11", {14.5f, -41}, {21.54f, -36.92f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"P_Point_12", {0.5f, -27.5f}, {14.77f, -30.15f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"P_Point_13", {0.5f, -54.5f}, {14.77f, -43.69f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"P_Point_14", {-13.5f, -41}, {8, -36.92f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"P_Point_15", {14.5f, -41}, {21.54f, -36.92f}, {16, 16}, 0, {0.46f, 0.46f}},
    {"N_Center_02", {0, 9.5f}, {-18.46f, 1.23f}, {30, 40}, 90, {1.03f, 1.03f}},
    {"P_Color_07", {0, 9.5f}, {-18.46f, 1.23f}, {84, 84}, 0, {0.82f, 0.82f}},
    {"N_Center_03", {0, 9.5f}, {-18.46f, 1.23f}, {30, 40}, -90, {1.03f, 1.03f}},
    {"P_Color_04", {0, 9.5f}, {-18.46f, 1.23f}, {84, 84}, 0, {0.82f, 0.82f}},
    {"N_Center_04", {0, 9.5f}, {-18.46f, 1.23f}, {30, 40}, 180, {1.03f, 1.03f}},
    {"P_Color_06", {0, 9.5f}, {-18.46f, 1.23f}, {84, 84}, 0, {0.82f, 0.82f}},
    {"N_Center_05", {0, 9.5f}, {-18.46f, 1.23f}, {30, 40}, 0, {1.03f, 1.03f}},
    {"P_Color_05", {0, 9.5f}, {-18.46f, 1.23f}, {84, 84}, 0, {0.82f, 0.82f}},
    {"N_Center_06", {0, 9.5f}, {-18.46f, 1.23f}, {30, 40}, 90, {1.03f, 1.03f}},
    {"P_Color_24", {0, 9.5f}, {-18.46f, 1.23f}, {84, 84}, 0, {0.82f, 0.82f}},
    {"N_Center_01", {0, 9.5f}, {-18.46f, 1.23f}, {30, 40}, 0, {1.03f, 1.03f}},
    {"P_Color_22", {0, 9.5f}, {-18.46f, 1.23f}, {84, 84}, 0, {0.82f, 0.82f}},
    {"P_Point_06", {0, 9.5f}, {-18.46f, 1.23f}, {24, 24}, 0, {0.62f, 0.62f}},
    {"N_ArrowPos_01", {0, 24}, {-18.46f, 16.17f}, {79, 63}, 0, {1.03f, 1.03f}},
    {"N_Center_11", {-1, -41}, {-17.46f, -34.28f}, {30, 40}, 90, {1.08f, 1.08f}},
    {"P_Color_09", {-1, -41}, {-17.46f, -34.28f}, {84, 84}, 0, {0.86f, 0.86f}},
    {"P_Color_19", {-1, -41}, {-17.46f, -34.28f}, {84, 84}, 0, {0.86f, 0.86f}},
    {"N_Center_10", {-1, -41}, {-17.46f, -34.28f}, {30, 40}, 90, {1.08f, 1.08f}},
    {"N_Center_09", {-1, -41}, {-17.46f, -34.28f}, {30, 40}, 0, {1.08f, 1.08f}},
    {"P_Color_17", {-1, -41}, {-17.46f, -34.28f}, {84, 84}, 0, {0.86f, 0.86f}},
    {"N_Center_08", {-1, -41}, {-17.46f, -34.28f}, {30, 40}, 0, {1.08f, 1.08f}},
    {"P_Color_14", {-1, -41}, {-17.46f, -34.28f}, {84, 84}, 0, {0.86f, 0.86f}},
    {"N_Center_07", {-1, -41}, {-17.46f, -34.28f}, {30, 40}, 90, {1.08f, 1.08f}},
    {"P_Color_08", {-1, -41}, {-17.46f, -34.28f}, {84, 84}, 0, {0.86f, 0.86f}},
    {"N_Center_00", {-1, -41}, {-17.46f, -34.28f}, {30, 40}, 0, {1.08f, 1.08f}},
    {"P_Color_18", {-1, -41}, {-17.46f, -34.28f}, {84, 84}, 0, {0.86f, 0.86f}},
    {"P_Point_07", {-1, -41}, {-17.46f, -34.28f}, {24, 24}, 0, {0.65f, 0.65f}},
    {"N_ArrowPos_00", {-1, -26.5f}, {-17.46f, -18.62f}, {79, 63}, 0, {1.08f, 1.08f}},
    {"P_Color_16", {0, 9.5f}, {-18.46f, 1.23f}, {84, 84}, 0, {0.82f, 0.82f}},
    {"P_Color_10", {-1, -41}, {-17.46f, -34.28f}, {84, 84}, 0, {0.86f, 0.86f}},
};
static const PaneEdit k_marks_ps5[] = {
    {"P_ZL_00", {-10, 18}, {0, 16.29f}, {135.71f, 54.29f}, 0, {0.8f, 0.8f}},
    {"P_Color_11", {-9, 17}, {0, 16.29f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_L_00", {-13, -3}, {0, -8.14f}, {149.29f, 32.57f}, 0, {0.8f, 0.8f}},
    {"P_Color_13", {-13, -3}, {0, -8.14f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_ZR_00", {10, 18}, {0, 16.29f}, {-135.71f, 54.29f}, 0, {0.8f, 0.8f}},
    {"P_Color_12", {9, 17}, {0, 16.29f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_R_00", {13, -3}, {0, -8.14f}, {-149.29f, 32.57f}, 0, {0.8f, 0.8f}},
    {"P_Color_23", {13, -3}, {0, -8.14f}, {96, 96}, 0, {1.3f, 1.3f}},
    {"P_Color_01", {13.5f, 9.5f}, {35.18f, 0.66f}, {64, 64}, 0, {1, 1}},
    {"P_Point_00", {13.5f, 9.5f}, {35.18f, 0.66f}, {16, 16}, 0, {0.75f, 0.75f}},
    {"P_Color_15", {-0.5f, -4}, {19.25f, -15.27f}, {64, 64}, 0, {1, 1}},
    {"P_Point_01", {-0.5f, -4}, {19.25f, -15.27f}, {16, 16}, 0, {0.75f, 0.75f}},
    {"P_Color_25", {-0.5f, 23}, {19.25f, 16.59f}, {64, 64}, 0, {1, 1}},
    {"P_Point_02", {-0.5f, 23}, {19.25f, 16.59f}, {16, 16}, 0, {0.75f, 0.75f}},
    {"P_Color_26", {-15, 9.5f}, {3.32f, 0.66f}, {64, 64}, 0, {1, 1}},
    {"P_Point_03", {-15, 9.5f}, {3.32f, 0.66f}, {16, 16}, 0, {0.75f, 0.75f}},
    {"P_Color_00", {-19, 37.2f}, {0, 41.15f}, {64, 64}, 0, {0.47f, 0.47f}},
    {"Nt_ControllerNNPlus_00", {-19, 37.2f}, {0, 41.15f}, {19, 19}, 0, {0.39f, 0.39f}},
    {"P_Color_02", {18.5f, 37.2f}, {0, 39.76f}, {64, 64}, 0, {0.48f, 0.48f}},
    {"Nt_ControllerNNMinus_00", {18.5f, 37.2f}, {0, 39.76f}, {19, 19}, 0, {0.4f, 0.4f}},
    {"P_Point_16", {0.5f, -27.5f}, {-17.96f, 13.47f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"P_Point_17", {0.5f, -54.5f}, {-17.96f, -9.62f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"P_Point_18", {-13.5f, -41}, {-29.5f, 1.92f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"P_Point_19", {14.5f, -41}, {-6.41f, 1.92f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"P_Point_08", {0.5f, -27.5f}, {-17.96f, 13.47f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"P_Color_03", {0.5f, -27.5f}, {-17.96f, 13.47f}, {64, 64}, 0, {0.89f, 0.89f}},
    {"P_Color_20", {0.5f, -54.5f}, {-17.96f, -9.62f}, {64, 64}, 0, {0.89f, 0.89f}},
    {"P_Point_09", {0.5f, -54.5f}, {-17.96f, -9.62f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"P_Color_21", {-13.5f, -41}, {-29.5f, 1.92f}, {64, 64}, 0, {0.89f, 0.89f}},
    {"P_Point_10", {-13.5f, -41}, {-29.5f, 1.92f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"P_Color_27", {14.5f, -41}, {-6.41f, 1.92f}, {64, 64}, 0, {0.89f, 0.89f}},
    {"P_Point_11", {14.5f, -41}, {-6.41f, 1.92f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"P_Point_12", {0.5f, -27.5f}, {-17.96f, 13.47f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"P_Point_13", {0.5f, -54.5f}, {-17.96f, -9.62f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"P_Point_14", {-13.5f, -41}, {-29.5f, 1.92f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"P_Point_15", {14.5f, -41}, {-6.41f, 1.92f}, {16, 16}, 0, {0.66f, 0.66f}},
    {"N_Center_02", {0, 9.5f}, {19.24f, -17.96f}, {30, 40}, 90, {1.16f, 1.16f}},
    {"P_Color_07", {0, 9.5f}, {19.24f, -17.96f}, {84, 84}, 0, {0.93f, 0.93f}},
    {"N_Center_03", {0, 9.5f}, {19.24f, -17.96f}, {30, 40}, -90, {1.16f, 1.16f}},
    {"P_Color_04", {0, 9.5f}, {19.24f, -17.96f}, {84, 84}, 0, {0.93f, 0.93f}},
    {"N_Center_04", {0, 9.5f}, {19.24f, -17.96f}, {30, 40}, 180, {1.16f, 1.16f}},
    {"P_Color_06", {0, 9.5f}, {19.24f, -17.96f}, {84, 84}, 0, {0.93f, 0.93f}},
    {"N_Center_05", {0, 9.5f}, {19.24f, -17.96f}, {30, 40}, 0, {1.16f, 1.16f}},
    {"P_Color_05", {0, 9.5f}, {19.24f, -17.96f}, {84, 84}, 0, {0.93f, 0.93f}},
    {"N_Center_06", {0, 9.5f}, {19.24f, -17.96f}, {30, 40}, 90, {1.16f, 1.16f}},
    {"P_Color_24", {0, 9.5f}, {19.24f, -17.96f}, {84, 84}, 0, {0.93f, 0.93f}},
    {"N_Center_01", {0, 9.5f}, {19.24f, -17.96f}, {30, 40}, 0, {1.16f, 1.16f}},
    {"P_Color_22", {0, 9.5f}, {19.24f, -17.96f}, {84, 84}, 0, {0.93f, 0.93f}},
    {"P_Point_06", {0, 9.5f}, {19.24f, -17.96f}, {24, 24}, 0, {0.69f, 0.69f}},
    {"N_ArrowPos_01", {0, 24}, {19.24f, -1.14f}, {79, 63}, 0, {1.16f, 1.16f}},
    {"N_Center_11", {-1, -41}, {-19.91f, -18.59f}, {30, 40}, 90, {1.13f, 1.13f}},
    {"P_Color_09", {-1, -41}, {-19.91f, -18.59f}, {84, 84}, 0, {0.91f, 0.91f}},
    {"P_Color_19", {-1, -41}, {-19.91f, -18.59f}, {84, 84}, 0, {0.91f, 0.91f}},
    {"N_Center_10", {-1, -41}, {-19.91f, -18.59f}, {30, 40}, 90, {1.13f, 1.13f}},
    {"N_Center_09", {-1, -41}, {-19.91f, -18.59f}, {30, 40}, 0, {1.13f, 1.13f}},
    {"P_Color_17", {-1, -41}, {-19.91f, -18.59f}, {84, 84}, 0, {0.91f, 0.91f}},
    {"N_Center_08", {-1, -41}, {-19.91f, -18.59f}, {30, 40}, 0, {1.13f, 1.13f}},
    {"P_Color_14", {-1, -41}, {-19.91f, -18.59f}, {84, 84}, 0, {0.91f, 0.91f}},
    {"N_Center_07", {-1, -41}, {-19.91f, -18.59f}, {30, 40}, 90, {1.13f, 1.13f}},
    {"P_Color_08", {-1, -41}, {-19.91f, -18.59f}, {84, 84}, 0, {0.91f, 0.91f}},
    {"N_Center_00", {-1, -41}, {-19.91f, -18.59f}, {30, 40}, 0, {1.13f, 1.13f}},
    {"P_Color_18", {-1, -41}, {-19.91f, -18.59f}, {84, 84}, 0, {0.91f, 0.91f}},
    {"P_Point_07", {-1, -41}, {-19.91f, -18.59f}, {24, 24}, 0, {0.68f, 0.68f}},
    {"N_ArrowPos_00", {-1, -26.5f}, {-19.91f, -2.2f}, {79, 63}, 0, {1.13f, 1.13f}},
    {"P_Color_16", {0, 9.5f}, {19.24f, -17.96f}, {84, 84}, 0, {0.93f, 0.93f}},
    {"P_Color_10", {-1, -41}, {-19.91f, -18.59f}, {84, 84}, 0, {0.91f, 0.91f}},
};
static const struct { const PaneEdit *e; size_t n; } k_marks[HW_DEVICE_COUNT] = {
    {k_marks_deck, sizeof k_marks_deck / sizeof *k_marks_deck},
    {k_marks_xbox, sizeof k_marks_xbox / sizeof *k_marks_xbox},
    {k_marks_ps5, sizeof k_marks_ps5 / sizeof *k_marks_ps5},
    {k_marks_ps5, sizeof k_marks_ps5 / sizeof *k_marks_ps5},
};

static float rdf(const uint8_t *p) { float f; memcpy(&f, p, 4); return f; }
static void wrf(uint8_t *p, float f) { memcpy(p, &f, 4); }

// The panes of a BFLYT (little endian), calls f with each pane section; false: not a layout
static bool each_pane(uint8_t *d, size_t n, bool (*f)(uint8_t *pane, void *ctx), void *ctx) {
    if (n < 0x14 || memcmp(d, "FLYT", 4) || d[4] != 0xFF || d[5] != 0xFE) return false;
    uint16_t hs = (uint16_t)(d[6] | d[7] << 8), ns = (uint16_t)(d[0x10] | d[0x11] << 8);
    size_t o = hs;
    for (uint16_t i = 0; i < ns && o + 8 <= n; i++) {
        uint32_t sz;
        memcpy(&sz, d + o + 4, 4);
        if (sz < 8 || o + sz > n) return false;
        if (sz >= 0x54 && (!memcmp(d + o, "pan1", 4) || !memcmp(d + o, "pic1", 4) || !memcmp(d + o, "txt1", 4) ||
                           !memcmp(d + o, "wnd1", 4) || !memcmp(d + o, "prt1", 4) || !memcmp(d + o, "bnd1", 4)))
            if (!f(d + o, ctx)) return false;
        o += sz;
    }
    return true;
}

typedef struct { const PaneEdit *e; size_t n; int found; const int *face; const PaneEdit *over; size_t nover; } EditCtx;
static const PaneEdit *edit_for(const uint8_t *pane, const EditCtx *c) {
    char name[25];
    memcpy(name, pane + 0x0C, 24);
    name[24] = 0;
    for (size_t i = 0; i < c->n; i++)
        if (!strcmp(name, c->e[i].name)) return &c->e[i];
    return NULL;
}
static bool check_pane(uint8_t *pane, void *ctx) {
    EditCtx *c = ctx;
    const PaneEdit *e = edit_for(pane, c);
    if (!e) return true;
    c->found++;
    return fabsf(rdf(pane + 0x2C) - e->was[0]) < 0.01f && fabsf(rdf(pane + 0x30) - e->was[1]) < 0.01f;
}
// The tips' marks on the face buttons, by their place on the Switch's close-up (east A, south B, north X, west Y: the
// order of glyphs_hud_positions' places). With A and B (or X and Y) bound to other buttons, a tip's mark goes on the
// button its Switch button is bound to, where the prompt's character points (#1091: with A and B swapped, the
// parry's tip marked the east button while the parry was on the south one): the device's mark of that place.
static const float k_face_was[4][2] = {{13.5f, 9.5f}, {-0.5f, -4}, {-0.5f, 23}, {-15, 9.5f}};
static const PaneEdit *face_target(const PaneEdit *e, const EditCtx *c) {
    if (!c->face) return e;
    int i = 0;
    while (i < 4 && (e->was[0] != k_face_was[i][0] || e->was[1] != k_face_was[i][1])) i++;
    int to = i < 4 ? c->face[i] : -1;
    if (to < 0 || to > 3 || to == i) return e;
    for (size_t k = 0; k < c->n; k++) {  // (the same kind of mark: the glow or the dot, told apart by their size)
        const PaneEdit *o = &c->e[k];
        if (o->was[0] == k_face_was[to][0] && o->was[1] == k_face_was[to][1] && o->size[0] == e->size[0]) return o;
    }
    return e;
}
static bool edit_pane(uint8_t *pane, void *ctx) {
    const PaneEdit *e = edit_for(pane, ctx);
    if (!e) return true;
    e = face_target(e, ctx);
    const EditCtx *c = ctx;
    for (size_t i = 0; i < c->nover; i++) if (!strcmp(c->over[i].name, e->name)) e = &c->over[i];
    wrf(pane + 0x2C, e->t[0]), wrf(pane + 0x30, e->t[1]);   // translation x, y
    wrf(pane + 0x40, e->rot);                               // rotation z
    wrf(pane + 0x44, e->scale[0]), wrf(pane + 0x48, e->scale[1]);
    wrf(pane + 0x4C, e->size[0]), wrf(pane + 0x50, e->size[1]);
    return true;
}

// The Switch's own close-ups (no device drawn over them): only the face buttons' marks move, to the Switch button's
// place their button is bound to
static bool switch_face_pane(uint8_t *pane, void *ctx) {
    EditCtx *c = ctx;
    const PaneEdit *e = edit_for(pane, c);
    if (!e) return true;
    for (int i = 0; i < 4; i++) {
        if (e->was[0] != k_face_was[i][0] || e->was[1] != k_face_was[i][1]) continue;
        int to = c->face[i];
        if (to >= 0 && to < 4 && to != i) wrf(pane + 0x2C, k_face_was[to][0]), wrf(pane + 0x30, k_face_was[to][1]);
    }
    return true;
}

int hw_illust_layout(int device, int layout, uint8_t *flyt, size_t n, const int face[4]) {
    if (device < 0 && layout == HW_LAYOUT_TIPS && face) {
        static const PaneEdit k_face_marks[] = {
            {"P_Color_01", {13.5f, 9.5f}}, {"P_Point_00", {13.5f, 9.5f}}, {"P_Color_15", {-0.5f, -4}},
            {"P_Point_01", {-0.5f, -4}}, {"P_Color_25", {-0.5f, 23}}, {"P_Point_02", {-0.5f, 23}},
            {"P_Color_26", {-15, 9.5f}}, {"P_Point_03", {-15, 9.5f}}};
        bool moved = false;
        for (int i = 0; i < 4; i++) moved |= face[i] != i;
        EditCtx c = {k_face_marks, sizeof k_face_marks / sizeof *k_face_marks, 0, face, NULL, 0};
        if (!moved || !each_pane(flyt, n, check_pane, &c) || c.found != (int)c.n) return 0;
        each_pane(flyt, n, switch_face_pane, &c);
        return c.found;
    }
    if (device < 0 || device >= HW_DEVICE_COUNT) return 0;
    EditCtx c = {layout == HW_LAYOUT_TIPS ? k_marks[device].e : k_tips[device].e,
                 layout == HW_LAYOUT_TIPS ? k_marks[device].n : k_tips[device].n, 0,
                 layout == HW_LAYOUT_TIPS ? face : NULL, NULL, 0};
    if (device == HW_DEVICE_PS4 && layout == HW_LAYOUT_CONTROLS) c.over = k_tips_ps4, c.nover = sizeof k_tips_ps4 / sizeof *k_tips_ps4;
    if (!each_pane(flyt, n, check_pane, &c) || c.found != (int)c.n) return 0;
    each_pane(flyt, n, edit_pane, &c);
    return c.found;
}

// ---- the tips' close-ups (PaMessageTipsDrcImageNN_00): the same part of the device's own drawing, enlarged. Each: the
// drawing (0 front, 1 top), the square's centre and side there (texels): ZL / L, ZR / R, the face buttons and the right
// stick, the left stick and the d-pad, as the Switch's close-ups frame them. A change to a crop or to a button's place
// in the drawings needs the marks above worked out again: (button - centre) * 152 / side, y up (#1651).
typedef struct { int view; float cx, cy, side; } TipCrop;
static const TipCrop k_tips_crop[HW_DEVICE_COUNT][4] = {
    {{1, 76, 36, 116}, {1, 500, 36, 116}, {0, 505, 56, 165}, {0, 71, 56, 168}},  // Steam Deck
    {{1, 170, 42, 112}, {1, 406, 42, 112}, {0, 367, 89, 235}, {0, 210, 88, 247}},  // Xbox
    {{1, 207, 42, 112}, {1, 369, 42, 112}, {0, 370, 84, 229}, {0, 208, 84, 237}},  // DualSense
    {{1, 207, 42, 112}, {1, 369, 42, 112}, {0, 370, 84, 229}, {0, 208, 84, 237}},  // DualShock 4
};

static void (*const k_draw[HW_DEVICE_COUNT][2])(Paint *) = {
    {deck_front, deck_top}, {xbox_front, xbox_top}, {ps5_front, ps5_top}, {ps4_front, ps5_top},
};

static void tip(int device, int which, Paint *p) {
    static uint8_t src[576 * 288 * 2];  // (the texture upload's thread only)
    const TipCrop *c = &k_tips_crop[device][which - HW_ILLUST_TIP_ZL];
    Paint s = {src, 576, c->view ? 100 : 288, 576 * 2};
    memset(src, 0, sizeof src);
    k_draw[device][c->view](&s);
    float k = c->side / (float)p->w;
    for (uint32_t y = 0; y < p->h; y++)
        for (uint32_t x = 0; x < p->w; x++) {  // (bilinear, the grey weighted by alpha)
            float sx = c->cx + (x + 0.5f - p->w / 2.0f) * k - 0.5f, sy = c->cy + (y + 0.5f - p->h / 2.0f) * k - 0.5f;
            int x0 = (int)floorf(sx), y0 = (int)floorf(sy);
            float fx = sx - x0, fy = sy - y0, a = 0, l = 0;
            for (int j = 0; j < 2; j++)
                for (int i = 0; i < 2; i++) {
                    int X = x0 + i, Y = y0 + j;
                    if (X < 0 || Y < 0 || X >= (int)s.w || Y >= (int)s.h) continue;
                    float wgt = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
                    const uint8_t *q = src + (uint64_t)Y * s.row + X * 2;
                    a += q[1] * wgt, l += q[0] * q[1] * wgt;
                }
            uint8_t *d = p->lin + (uint64_t)y * p->row + x * 2;
            d[0] = a > 0 ? (uint8_t)lroundf(l / a) : 0;
            d[1] = (uint8_t)lroundf(a);
        }
}

void hw_illust_draw(int device, int which, uint32_t w, uint32_t h, uint8_t *lin, uint32_t row) {
    if (device < 0 || device >= HW_DEVICE_COUNT || which < 0 || which >= HW_ILLUST_COUNT) return;
    Paint p = {lin, w, h, row};
    for (uint32_t y = 0; y < h; y++) memset(lin + (uint64_t)y * row, 0, w * 2);
    if (which <= HW_ILLUST_TOP) k_draw[device][which](&p);
    else tip(device, which, &p);
}
