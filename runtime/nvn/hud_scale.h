// Gameplay > HUD size: the HUD's panes scale from the part of the screen they are in (exec.c hud_patch, scissor_rect), so
// the hearts stay in their corner and the minimap in its. The screen is three by three zones: a pane in an outer zone
// goes to that edge, one in the middle (the stamina wheel) to the centre. All in the view, the panes' own matrices: on
// screen a point p goes to anchor + (p - anchor) x s.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

// The anchor of a pane centred at c, on a screen from -edge to edge
static inline float hud_anchor(float c, float edge) { return c < -edge / 3 ? -edge : c > edge / 3 ? edge : 0; }

// While a quick menu is up its bar keeps the game's size: a pane centred at x, y in the middle of the screen and not low
// down, where the rest of the HUD (the hearts, the minimap, the clock) never is
static inline bool hud_quick_keeps(float x, float y, float edge_x, float edge_y) {
    return x > -0.72f * edge_x && x < 0.72f * edge_x && y > -0.4f * edge_y && y < 0.85f * edge_y;
}

// PauseMenuInfo's header/footer occupy the outer bands; the inventory and description stay centered.
static inline float hud_pause_anchor(float y, float edge_y) {
    if (edge_y <= 0 || !isfinite(y)) return 0;
    return y > (250.0f / 360) * edge_y ? 1 : y < -(280.0f / 360) * edge_y ? -1 : 0;
}

static inline float hud_pause_edge_dy(float y, float shape) {
    return shape > 0 && shape < 1 ? hud_pause_anchor(y, shape) * (1 - shape) : 0;
}

// Where a pause page's pane (not a window's frame part) goes on a taller window, from its place on the window (x0..x1,
// bottom..top, -1..1 in the 16:9 band): one at the band's top or bottom edge goes with that edge, a full-width one out
// in the outer bands too, and a full-width one about the middle (the album's and the runes' panel behind the pictures)
// grows over the window's height. By its middle alone, parts of the map frame's chrome on those pages stayed in the band
// while the rest of their piece moved: a light square at its bottom-right corner, a seam under the header (#1551).
// Gives a move (dy) or a stretch about a centre, in projected y.
static inline void hud_pause_pane_place(float x0, float x1, float bottom, float top, float shape, float *dy,
                                        float *stretch, float *about) {
    *dy = 0, *stretch = 1, *about = 0;
    if (!(shape > 0 && shape < 1)) return;
    float center = (top + bottom) / 2, h = top - bottom;
    bool at_top = top >= shape - 0.005f, at_bottom = bottom <= -shape + 0.005f, wide = x1 - x0 >= 1.98f;
    if (at_top != at_bottom) *dy = (at_top ? 1 : -1) * (1 - shape);
    else if (at_top) return;  // (over the band's whole height)
    else if (wide && fabsf(center) < 0.02f && h > 0.01f) *stretch = 1 + 2 * (1 - shape) / h, *about = center;
    else if (wide && fabsf(center) > 0.5f * shape) *dy = copysignf(1 - shape, center);
    else *dy = hud_pause_edge_dy(center, shape);
}

// ui2d's four window pieces share parent bounds and border margins. Recognize their relationships,
// so only a screen-wide pause frame expands; an item description or a modal window keeps its geometry.
// 1/-1: horizontal top/bottom strip; 2: vertical end, which must grow with both strips.
static inline int hud_pause_frame_part(const float *margin, float w, float h, const float *rc) {
    float rw = rc[0], rh = rc[1], x = rc[2], y = rc[3];
    if (!isfinite(w) || !isfinite(h) || w <= 0 || h <= 0 || rw <= 0 || rh <= 0 || rw >= w || rh >= h)
        return 0;
    float tol = 1e-5f * fmaxf(w, h);
    bool horizontal = fabsf(w - rw - rh) < tol, vertical = fabsf(h - rh - rw) < tol;
    bool border = false;
    for (int i = 0; i < 4; i++) border |= isfinite(margin[i]) && fabsf(margin[i] - (horizontal ? rh : rw)) < tol;
    if (!border) return 0;
    if (horizontal && fabsf(x + w / 2) < tol && fabsf(y - h / 2) < tol) return 1;
    if (horizontal && fabsf(x + w / 2 - rh) < tol && fabsf(y + h / 2 - rh) < tol) return -1;
    if (vertical && ((fabsf(x - w / 2 + rw) < tol && fabsf(y - h / 2) < tol) ||
                     (fabsf(x + w / 2) < tol && fabsf(y - h / 2 + rw) < tol))) return 2;
    return 0;
}

// A piece of a w x h window of ui2d: each of the four has one of its corners at the window's. A pane that is no window
// leaves the last window's size in its constants, so the size alone can't tell (#1551).
static inline bool hud_window_piece(float w, float h, const float *rc) {
    float tol = 1e-5f * fmaxf(w, h);
    return w > 0 && h > 0 && rc[0] > 0 && rc[1] > 0 && rc[0] <= w + tol && rc[1] <= h + tol &&
           (fabsf(rc[2] + w / 2) < tol || fabsf(rc[2] + rc[0] - w / 2) < tol) &&
           (fabsf(rc[3] - h / 2) < tol || fabsf(rc[3] - rc[1] + h / 2) < tol);
}

// DoCommand's action cluster stays in the same native band as conversation prompts through event entry/exit.
static inline bool hud_context_keeps(bool enabled, float x, float y, float edge_x, float edge_y) {
    return enabled && x > -0.2f * edge_x && x < 0.45f * edge_x &&
           y > -(300.0f / 360) * edge_y && y < -(160.0f / 360) * edge_y;
}

// A pane's view rows (3 x 4, row 2 its depth: projected x = m00 x / -z, y = m11 y / -z)
static inline void hud_scale_view(float *v, float s, float m00, float m11, float ax, float ay) {
    for (int k = 0; k < 4; k++) {
        v[k] = s * v[k] - (1 - s) * ax / m00 * v[8 + k];
        v[4 + k] = s * v[4 + k] - (1 - s) * ay / m11 * v[8 + k];
    }
}

// A text's combined matrix on the console's 16:9 projection, from its y to x scale. A location's name grows and shrinks
// unevenly as it comes and goes (up to 6 % off 16:9): on a wider window it still counts, or a second name shape times as
// wide showed beside the fading one (#1243). A projection already widened to the window is shape times 16:9.
static inline bool hud_text_flat(float ratio, float shape) {
    float r = ratio * 9 / 16;
    return fabsf(r - 1) < 0.0011f || (shape > 1 && r > 0.8f && r < fminf(1.12f, sqrtf(shape)));
}

// Combined HUD matrices need the flat console projection corrected once. ui2d glyphs (128 bytes, Y flipped)
// already use the taller projection, including nonuniform scale during a location title's appearance. A text placed
// at the layout's very middle has no translation; in a talk window it is still part of the window (centred_ok): a
// sign's text block sits there, and on a taller window with HUD at edges it stayed while its box went down to the
// bottom edge with the rest of the talk window, the text above the box (#947).
static inline bool hud_combined_shape_at(const float *m, unsigned long long size, float shape, float scale[2],
                                         bool centred_ok) {
    if (!(m[0] > 0 && m[5] != 0 && m[14] == -1 && m[15] > 0 &&
          !m[1] && !m[2] && !m[4] && !m[6] && !m[8] && !m[9] && !m[12] && !m[13] && (m[3] || m[7] || centred_ok)))
        return false;
    bool flat = fabsf(fabsf(m[5]) / m[0] - 16.0f / 9.0f) < 0.002f;
    if (!flat && !(shape < 1 && size == 128 && m[5] < 0)) return false;
    scale[0] = flat && shape > 1 ? 1 / shape : 1;
    scale[1] = flat && shape < 1 ? shape : 1;
    return true;
}
static inline bool hud_combined_shape(const float *m, unsigned long long size, float shape, float scale[2]) {
    return hud_combined_shape_at(m, size, shape, scale, false);
}

// Recover the 16:9 layout translation (x, y) from a combined projection * view matrix already reshaped for `shape`.
static inline void hud_combined_layout_xy(const float *m, float shape, float *lx, float *ly) {
    float m11 = 2.7474774f * fminf(shape, 1.0f);
    float m00 = 2.7474774f / (16.0f / 9.0f) / fmaxf(shape, 1.0f);
    *lx = m[3] / m00;
    *ly = m[7] / m11;
}

// A matrix with the view already in it (4 x 4 rows, row 3 its w: text, the clock)
static inline void hud_scale_matrix(float *m, float s, float ax, float ay) {
    for (int k = 0; k < 4; k++) {
        m[k] = s * m[k] + (1 - s) * ax * m[12 + k];
        m[4 + k] = s * m[4 + k] + (1 - s) * ay * m[12 + k];
    }
}

// A scissor's position and length in pixels, on one axis of a screen centred at c. moved: how far HUD at edges has
// already taken it; the panes shrink to their 16:9 edge first and move after, so its anchor moves with it.
static inline void hud_scale_span(double *pos, double *len, double c, double edge, float s, double moved) {
    double a = c + moved + hud_anchor((float)(*pos + *len / 2 - moved - c), (float)edge);
    *pos = a + (*pos - a) * s;
    *len *= s;
}

// HUD at edges: where the middle of the HUD ends and its top part begins, as a share of the 16:9 band's height above
// the middle. Under it: the quick menus' bar (its pieces reach about 0.41) and a chest's item box (0.38). Over it: the
// area name (about 0.53) and the hearts.
#define HUD_EDGE_TOP 0.46f

// HUD at edges keeps only the quick menus' bar itself in place while one is up (the item frames, their brackets and
// page dots), not all that hud_quick_keeps keeps for HUD size. The area name over it stays at the window's edge like
// the rest of the HUD, instead of dropping onto the bar while a quick menu is up.
static inline bool hud_quick_bar(float x, float y, float edge_x, float edge_y) {
    return hud_quick_keeps(x, y, edge_x, edge_y) && y < HUD_EDGE_TOP * edge_y;
}

// The same for a scissor at cx, cy in pixels (y down) on a gw x gh target, on a taller window (edge_x 1). It tested only
// y before, so on 4:3 the minimap's mask stayed while the minimap went to the edge, cutting it in half.
static inline bool hud_quick_bar_px(double cx, double cy, double gw, double gh, double shape) {
    return gw > 0 && gh > 0 && hud_quick_bar((float)(cx / gw * 2 - 1), (float)(1 - cy / gh * 2), 1, (float)shape);
}

// A talk's layout can outlive its event while it fades. Incidental speech in play must not acquire this hold.
static inline bool hud_dialogue_holds(bool held, bool event, bool draws) {
    return draws && (event || held);
}

// HUD at edges this frame: 0 off, 1 the HUD in play, 2 an event. Off in menus, the title and a load, like HUD size. In
// an event (a talk, a chest's "You got" box) only the top part moves (hud_edge_moves): a box's top edge went to the
// window's edge while the box and its text stayed in the 16:9 band (#599), and the area name, still fading out when an
// event starts, stays at the edge instead of dropping into the band.
static inline int hud_edge_mode(bool setting, float shape, bool menu, bool title, bool loading, bool event) {
    if (!setting || fabsf(shape - 1.0f) < 0.005f || menu || title || loading) return 0;
    return event ? 2 : 1;
}

// Whether a pane centred at y goes to the edge in that mode
static inline bool hud_edge_moves(int mode, float y, float edge_y) {
    return mode == 1 || (mode == 2 && y > HUD_EDGE_TOP * edge_y);
}

// Whether a quick menu's bar is tracked (hud_quick): with HUD size or HUD at edges. Only HUD size did, so with HUD at
// edges alone the top pieces of the quick-select frames went to the window's top edge without the rest (#696).
static inline bool hud_quick_tracked(int hud_size, bool hud_edges) { return hud_size != 100 || hud_edges; }

// On windows taller than 16:9 (shape < 1), outer vertical anchors move from the 16:9 edge (shape) to the window edge (1)
static inline float hud_edge_dy(float ay, float edge_y, float shape) {
    if (shape >= 1 || edge_y <= 0) return 0;
    return (ay / edge_y) * (1.0f - shape);
}

// Offset a pane's view matrix vertically by dy in projected coordinates
static inline void hud_edge_view(float *v, float m11, float dy) {
    if (dy == 0) return;
    for (int k = 0; k < 4; k++)
        v[4 + k] -= dy / m11 * v[8 + k];
}

// Offset a matrix with the view already in it (text, the clock) vertically by dy
static inline void hud_edge_matrix(float *m, float dy) {
    if (dy == 0) return;
    for (int k = 0; k < 4; k++)
        m[4 + k] += dy * m[12 + k];
}

// Offset a scissor rectangle vertically on a screen taller than 16:9
static inline double hud_edge_scissor_dy(double y_center, double gh, double shape) {
    if (shape >= 1 || gh <= 0) return 0;
    float my = (float)(y_center / gh * 2.0 - 1.0);
    double dir = my > 1.0f / 3.0f ? 1.0 : my < -1.0f / 3.0f ? -1.0 : 0.0;
    return dir * (gh / 2.0) * (1.0 - shape);
}

// A HUD part kept whole (ui_layout.c, rt_ui_layout_pane_draw): all its panes take the part's anchor instead of each
// the zone of its own centre. The champions' abilities are a column from the top-left zone into the middle one: each
// icon and each count went to the anchor of the zone it was in, so at another HUD size the column broke apart and
// icons left their counts (#913). The scope marker carries the part's layout kind (UI_LAYOUT_*, ui_layout.h) in the low
// bits and its anchor, -1, 0 or 1 on each axis, above them.
// (HUD_MARKERS: MainScreen3D, the names and markers over the world's people; HUD_BUBBLES: Message3D_00, what people say
// over their heads; HUD_MIRROR, HUD_MAP, HUD_MINIMAP, HUD_FLIP, HUD_TURN: Mirrored world, ui_layout.c ui_mirror_marker;
// HUD_LIST_MASK: the background drawn back over the ends of a shop's list, ui_layout.c ui_shop_part)
enum { HUD_KIND_MASK = 0xf, HUD_GROUP = 0x10, HUD_WORLD_3D = 0x200, HUD_MARKERS = 0x400, HUD_BUBBLES = 0x800,
       HUD_MIRROR = 0x1000, HUD_MAP = 0x2000, HUD_MINIMAP = 0x4000, HUD_FLIP = 0x8000, HUD_LIST_MASK = 0x10000,
       HUD_TURN = 0x20000 };
static inline unsigned hud_group_kind(unsigned kind, int ax, int ay) {
    return HUD_GROUP | (kind & HUD_KIND_MASK) | (unsigned)(ax + 1) << 5 | (unsigned)(ay + 1) << 7;
}
static inline int hud_group_ax(unsigned kind) { return (int)(kind >> 5 & 3) - 1; }
static inline int hud_group_ay(unsigned kind) { return (int)(kind >> 7 & 3) - 1; }

// Gameplay > Mirrored world (ui_layout.c ui_mirror_marker): the scene is flipped after the game draws it, the HUD isn't.
// A marker over the world (a subtree of MainScreen3D_00, scope HUD_MIRROR) goes to the mirrored side of the screen
// about its root's x in layout units (the anchor, the scope's second value), its own panes and text unflipped: every
// pane of it moves by -2 x anchor, in the layer's view, before the other HUD changes (wide view's world_pos too, which
// scales the moved translation as it does the game's). The HUD layers' projection is 40 degrees at 16:9, x = HUD_M00 x
// / -z: a matrix with it in it (text: projection x view) moves by HUD_M00 x dx, a pane's view (3 x 4 rows) by dx.
// The full world map's markers (AppMap's, the layout's scope marked HUD_MAP) the same way, about the centre of
// the map's terrain, which exec.c draws flipped, and only over a frame's terrain that was flipped. The HUD minimap's (AppMap's
// in play, HUD_MINIMAP) about the minimap's centre instead, where exec.c flips its terrain capture: the anchor less the
// centre.
#define HUD_M00 (2.7474774f * 9.0f / 16.0f)
static inline uint64_t hud_anchor_bits(float x) { uint32_t u; memcpy(&u, &x, 4); return u; }
static inline float hud_anchor_float(uint64_t bits) { uint32_t u = (uint32_t)bits; float x; memcpy(&x, &u, 4); return x; }
static inline float hud_mirror_dx(float anchor) { return -2 * anchor; }
static inline void hud_mirror_view(float *v, float dx) { v[3] += dx; }
// (the minimap's north mark: at its mirrored place about the centre and turned the other way, its letter not reversed)
static inline void hud_mirror_turn(float *v, float centre) {
    v[1] = -v[1], v[2] = -v[2], v[3] = 2 * centre - v[3];
    v[4] = -v[4], v[8] = -v[8];
}
static inline void hud_mirror_matrix(float *m, float dx) { m[3] += HUD_M00 * dx; }
// On windows wider than 16:9 (shape > 1), outer horizontal anchors move from the 16:9 edge (1/shape) to the window edge (1)
static inline float hud_edge_dx(float ax, float edge_x, float shape) {
    if (shape <= 1 || edge_x <= 0) return 0;
    return (ax / edge_x) * (1.0f - edge_x);
}

// Offset a pane's view matrix horizontally by dx in projected coordinates
static inline void hud_edge_view_x(float *v, float m00, float dx) {
    if (dx == 0) return;
    for (int k = 0; k < 4; k++)
        v[k] -= dx / m00 * v[8 + k];
}

// Offset a matrix with the view already in it (text, the clock) horizontally by dx
static inline void hud_edge_matrix_x(float *m, float dx) {
    if (dx == 0) return;
    for (int k = 0; k < 4; k++)
        m[k] += dx * m[12 + k];
}

// Offset a scissor rectangle horizontally on a screen wider than 16:9
static inline double hud_edge_scissor_dx(double x_center, double gw, double shape) {
    if (shape <= 1 || gw <= 0) return 0;
    double edge_x = 1.0 / shape;
    float mx = (float)(x_center / gw * 2.0 - 1.0);
    double dir = mx > edge_x / 3.0 ? 1.0 : mx < -edge_x / 3.0 ? -1.0 : 0.0;
    return dir * (gw / 2.0) * (1.0 - edge_x);
}

// Executing scopes may nest through cached command lists. Overflow preserves the outer owner.
typedef struct { unsigned kind, depth, overflow, parent[16]; } HudScope;
static inline void hud_scope_enter(HudScope *s, unsigned kind) {
    if (s->depth == 16 || s->overflow) { s->overflow++; return; }
    s->parent[s->depth++] = s->kind; s->kind = kind;
}
static inline void hud_scope_leave(HudScope *s) {
    if (s->overflow) { s->overflow--; return; }
    s->kind = s->depth ? s->parent[--s->depth] : 0;
}


// A window's local background capture samples the final image in console UV coordinates.
// Reshape that source rectangle and move its center with the window, leaving the local mask alone.
// A taller window's final image has more rows than the 16:9 band the window sits in (height x shape); a wider one's
// more columns (width / shape: #1093, a 21:9 screen's conversation box showed the scene beside it).
static inline bool hud_capture_crop(float *g, float shape, float dy) {
    if (!(shape > 0 && shape != 1 && isfinite(g[22]) && isfinite(g[23]) &&
          isfinite(g[24]) && g[24] > 0 && isfinite(g[25]) && g[25] > 0 && isfinite(g[26]))) return false;
    // A capture of the whole picture (the quick menus' blurred background, scale 1 x 1) has nothing beside it to leave
    // out: narrowed, the background showed the middle of the scene stretched over it, the HUD twice (#1305).
    if (g[24] >= 0.999f && g[25] >= 0.999f) return false;
    if (shape > 1) {
        g[24] /= shape;
        return true;
    }
    g[25] *= shape;
    float shift = -dy / (2 * g[25]);
    g[22] += sinf(g[26]) * shift;
    g[23] += cosf(g[26]) * shift;
    return true;
}
