// Cheats > Interactive map (settings.h map_atlas, #1308): on the game's own map, where every Korok seed, shrine,
// mini-boss, treasure chest, stable, great fairy, memory of a picture and tower is, those done and those left. D-pad Down
// (the raw input BIND_DOWN, as the hints', or what Controls > Interactive map is bound to) shows and hides it; panning,
// zooming, stamps and travel stay the game's. Only drawn: the places and their state are the
// reader's (runtime/collectibles.c collectibles_places), taken again a few times a second, and nothing is written.
//
// Far out, the places of a square of the map are drawn as one number, how many are left, with the colours of their kinds (a
// grey check when none is), the squares fixed to the ground so that panning doesn't regroup them. Closer, each is
// drawn in its place: what is left in its kind's colour, what is done smaller, grey and with a check.
// A strip along the bottom of the map has the kinds and, last, whether what is done is drawn too: D-pad Left and Right
// choose one, D-pad Up switches it (the light beacons' button, while this is open). With a keyboard the arrows and Enter do
// too, and with the PC mouse pointer a click on an icon or on the prompt (runtime/map_strip.h, whose keys and clicks the
// game's map doesn't get).
// Sizes are in a 2560x1440 picture's pixels, times u (as the hints in menu.mm).
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <SDL3/SDL_scancode.h>
#include <SDL3/SDL_timer.h>

#include "imgui.h"
#include "i18n.h"
#include "map_atlas.h"
extern "C" {
#include "../input_bind.h"
#include "../map_strip.h"
#include "../nvn/glyphs.h"
#include "../nvn/output_scale.h"
#include "../settings.h"
uint64_t input_buttons_now(void), input_buttons_keyboard(void);  // (runtime/hle/input.c)
}

#define SINGLE_ZOOM .17f  // from this zoom of the map on (its steps: .045, .1, .28, 1), each place on its own
#define CELL 104.f        // a square's side
#define NEAR 36.f         // the cursor names the nearest place within this

struct Kind {
    const char *one, *many;  // its names
    int r, g, b;
    void (*icon)(ImDrawList *dl, ImVec2 c, float s, ImU32 col);
};
// Our own icons, as the hints' in menu.mm: a tent for a stable, a flower for a great fairy, a picture for a
// memory, a tower; centre c, size s
static void icon_stable(ImDrawList *dl, ImVec2 c, float s, ImU32 col) {
    dl->AddTriangleFilled(ImVec2(c.x - s, c.y - .05f * s), ImVec2(c.x, c.y - .95f * s), ImVec2(c.x + s, c.y - .05f * s), col);
    dl->AddRectFilled(ImVec2(c.x - .72f * s, c.y), ImVec2(c.x - .26f * s, c.y + .85f * s), col);
    dl->AddRectFilled(ImVec2(c.x + .26f * s, c.y), ImVec2(c.x + .72f * s, c.y + .85f * s), col);
    dl->AddRectFilled(ImVec2(c.x - .72f * s, c.y), ImVec2(c.x + .72f * s, c.y + .22f * s), col);
}
static void icon_fairy(ImDrawList *dl, ImVec2 c, float s, ImU32 col) {
    for (int i = 0; i < 5; i++) {
        float t = i * 1.2566371f - 1.5707963f;
        dl->AddCircleFilled(ImVec2(c.x + cosf(t) * .56f * s, c.y + sinf(t) * .56f * s), .4f * s, col, 12);
    }
    dl->AddCircleFilled(c, .26f * s, IM_COL32(4, 22, 34, (col >> IM_COL32_A_SHIFT) & 0xff), 12);
}
static void icon_memory(ImDrawList *dl, ImVec2 c, float s, ImU32 col) {
    dl->AddRect(ImVec2(c.x - .85f * s, c.y - .7f * s), ImVec2(c.x + .85f * s, c.y + .7f * s), col, .1f * s, 0, fmaxf(1.5f, .2f * s));
    dl->AddTriangleFilled(ImVec2(c.x - .65f * s, c.y + .5f * s), ImVec2(c.x - .1f * s, c.y - .2f * s), ImVec2(c.x + .5f * s, c.y + .5f * s), col);
    dl->AddCircleFilled(ImVec2(c.x + .4f * s, c.y - .25f * s), .17f * s, col, 10);
}
static void icon_tower(ImDrawList *dl, ImVec2 c, float s, ImU32 col) {
    dl->AddQuadFilled(ImVec2(c.x - .22f * s, c.y - .4f * s), ImVec2(c.x + .22f * s, c.y - .4f * s), ImVec2(c.x + .42f * s, c.y + .95f * s),
                      ImVec2(c.x - .42f * s, c.y + .95f * s), col);
    dl->AddRectFilled(ImVec2(c.x - .75f * s, c.y - .55f * s), ImVec2(c.x + .75f * s, c.y - .3f * s), col);
    dl->AddTriangleFilled(ImVec2(c.x - .35f * s, c.y - .6f * s), ImVec2(c.x, c.y - 1.05f * s), ImVec2(c.x + .35f * s, c.y - .6f * s), col);
}

static const Kind kinds[ATLAS_KINDS] = {
    {"Korok seed", "Korok seeds", 158, 226, 92, collect_leaf},
    {"Shrine", "Shrines", 255, 166, 64, collect_temple},
    {"Mini-boss", "Mini-bosses", 246, 96, 104, collect_boss},
    {"Treasure chest", "Treasure chests", 250, 220, 96, collect_chest},
    {"Horse stable", "Stables", 214, 158, 110, icon_stable},
    {"Great fairy", "Great fairies", 246, 140, 214, icon_fairy},
    {"Memory", "Memories", 176, 150, 255, icon_memory},
    {"Tower", "Towers", 92, 204, 255, icon_tower},
};

static_assert(STRIP_ITEMS == ATLAS_KINDS + 1, "the strip has the kinds and done / left");
bool map_atlas_open(void) { return g_settings.map_atlas && map_strip_open(); }

// The d-pad's buttons pressed since the last frame with the map up (one already down as the map opens isn't). A
// controller's: a keyboard's keys go to the strip as they are pressed (input.c strip_press)
static uint64_t presses(void) {
    static uint64_t was, seen;
    uint64_t now = input_buttons_now() & ~input_buttons_keyboard(), t = SDL_GetTicks();
    if (t - seen > 250) was = ~0ull;
    seen = t;
    uint64_t p = now & ~was;
    was = now;
    return p;
}

static bool kind_shown(int k) { return !(g_settings.map_atlas_off >> k & 1); }
static bool place_reached(const CollectPlace &p) { return p.tower || g_settings.map_atlas_all; }
static bool place_shown(const CollectPlace &p) {
    return kind_shown(p.kind) && place_reached(p) && !(g_settings.map_atlas_left && p.state == PLACE_DONE);
}

static void place_icon(ImDrawList *dl, ImVec2 c, float u, const Kind &k, bool done, float a) {
    float s = (done ? 10 : 16) * u;
    dl->AddCircleFilled(c, s * 1.55f, collect_col(6, 20, 30, (done ? .55f : .78f) * a), done ? 14 : 20);
    k.icon(dl, c, s, done ? collect_col(150, 160, 166, .9f * a) : collect_col(k.r, k.g, k.b, a));
    if (!done) return;
    ImVec2 m(c.x + 11 * u, c.y + 10 * u);
    collect_check(dl, m, 6 * u, collect_col(6, 20, 30, a), 5 * u);
    collect_check(dl, m, 6 * u, collect_col(210, 222, 228, a), 2.6f * u);
}

// The squares: how many places are in one, how many of them are left, and of which kinds (a bit for each)
struct Cell { unsigned short all, left; unsigned kinds; };
enum { COLS = 64, ROWS = 48 };

static void draw_cells(ImDrawList *dl, const CollectPlace *p, int n, const CollectMapView &v, float cx, float cy, float s, float u,
                       ImVec2 lo, ImVec2 hi, float a) {
    static Cell cells[ROWS][COLS];
    memset(cells, 0, sizeof cells);
    float side = CELL * u, kx = (v.mirror ? -v.scale[0] : v.scale[0]) * v.zoom * s, kz = v.scale[1] * v.zoom * s;
    float ox = cx + (v.mirror ? -v.translate[0] : v.translate[0]) * s, oy = cy - v.translate[1] * s;  // (the world's middle on the screen)
    int c0 = (int)floorf((lo.x - ox) / side), r0 = (int)floorf((lo.y - oy) / side);
    for (int i = 0; i < n; i++) {
        if (!place_shown(p[i])) continue;
        int c = (int)floorf(p[i].x * kx / side) - c0, r = (int)floorf(p[i].z * kz / side) - r0;
        if (c < 0 || r < 0 || c >= COLS || r >= ROWS) continue;
        Cell &q = cells[r][c];
        q.all++;
        if (p[i].state != PLACE_DONE) q.left++, q.kinds |= 1u << p[i].kind;
    }
    float fs = 30 * u;
    ImFont *font = collect_font("0", nullptr);
    for (int r = 0; r < ROWS; r++)
        for (int c = 0; c < COLS; c++) {
            const Cell &q = cells[r][c];
            float x = ox + (c + c0 + .5f) * side, y = oy + (r + r0 + .5f) * side;
            if (!q.all || x < lo.x - side || x > hi.x + side || y < lo.y - side || y > hi.y + side) continue;
            if (!q.left) {
                dl->AddCircleFilled(ImVec2(x, y), 13 * u, collect_col(6, 20, 30, .55f * a), 16);
                collect_check(dl, ImVec2(x, y), 7 * u, collect_col(170, 182, 188, a), 3 * u);
                continue;
            }
            int list[ATLAS_KINDS], m = 0;
            for (int k = 0; k < ATLAS_KINDS; k++)
                if (q.kinds >> k & 1) list[m++] = k;
            char num[8];
            snprintf(num, sizeof num, "%d", q.left);
            float nw = font->CalcTextSizeA(fs, FLT_MAX, 0, num).x, icon = m == 1 ? 30 * u : 0, dots = m > 1 ? m * 11 * u : 0;
            float w = fmaxf(nw + icon, dots) + 18 * u, h = (m > 1 ? 46 : 36) * u;
            dl->AddRectFilled(ImVec2(x - w * .5f, y - h * .5f), ImVec2(x + w * .5f, y + h * .5f), collect_col(6, 20, 30, .8f * a), 12 * u);
            float tx = x - (nw + icon) * .5f, ty = y - h * .5f + 18 * u;
            if (m == 1) kinds[list[0]].icon(dl, ImVec2(tx + 12 * u, ty), 12 * u, collect_col(kinds[list[0]].r, kinds[list[0]].g, kinds[list[0]].b, a));
            dl->AddText(font, fs, ImVec2(tx + icon, ty - fs * .56f), collect_col(244, 250, 255, a), num);
            for (int i = 0; m > 1 && i < m; i++)  // (what they are: a dot of each kind's colour)
                dl->AddCircleFilled(ImVec2(x + (i - (m - 1) * .5f) * 11 * u, y + h * .5f - 9 * u), 4 * u,
                                    collect_col(kinds[list[i]].r, kinds[list[i]].g, kinds[list[i]].b, a), 10);
        }
}

static void draw_singles(ImDrawList *dl, const CollectPlace *p, int n, const CollectMapView &v, float cx, float cy, float s, float u,
                         ImVec2 lo, ImVec2 hi, float a) {
    float kx = (v.mirror ? -v.scale[0] : v.scale[0]) * v.zoom * s, kz = v.scale[1] * v.zoom * s;
    float ox = cx + (v.mirror ? -v.translate[0] : v.translate[0]) * s, oy = cy - v.translate[1] * s;
    ImVec2 cur(ox + v.cursor[0] * kx, oy + v.cursor[1] * kz);
    float near = NEAR * u * NEAR * u;
    const CollectPlace *at = nullptr;
    for (int pass = 0; pass < 2; pass++)  // (what is left over what is done)
        for (int i = 0; i < n; i++) {
            bool done = p[i].state == PLACE_DONE;
            if (done == (pass == 1) || !place_shown(p[i])) continue;
            ImVec2 c(ox + p[i].x * kx, oy + p[i].z * kz);
            if (c.x < lo.x - 30 * u || c.x > hi.x + 30 * u || c.y < lo.y - 30 * u || c.y > hi.y + 30 * u) continue;
            place_icon(dl, c, u, kinds[p[i].kind], done, a);
            float d = (c.x - cur.x) * (c.x - cur.x) + (c.y - cur.y) * (c.y - cur.y);
            if (d <= near) near = d, at = &p[i];  // (of two as near, the one drawn on top)
        }
    if (!at) return;
    static const char *named;  // (the menu's font is given its letters, for a name the game's font lacks)
    const char *kind = tr(kinds[at->kind].one), *own = collectibles_place_name(at), *name = own ? own : kind;
    if (own && own != named) ui_register_glyphs(own), named = own;
    char state[160];
    snprintf(state, sizeof state, "%s%s%s", own ? kind : "", own ? ": " : "", tr(at->state == PLACE_DONE ? "Done" : at->state == PLACE_FOUND ? "Found, not cleared" : "Not done yet"));
    ImFont *big = collect_font(name, nullptr), *small = collect_font(state, nullptr);
    float w = fmaxf(big->CalcTextSizeA(38 * u, FLT_MAX, 0, name).x, small->CalcTextSizeA(30 * u, FLT_MAX, 0, state).x);
    // (under the cursor's frame, or over it low on the map, where the strip is: the game's own labels go at its sides)
    ImVec2 t(fminf(fmaxf(cur.x - w * .5f, lo.x + 20 * u), hi.x - 20 * u - w), cur.y + 62 * u);
    if (t.y > hi.y - 230 * u) t.y = cur.y - 140 * u;
    collect_haze(dl, ImVec2(t.x, t.y + 6 * u), ImVec2(t.x + w, t.y + 72 * u), 26 * u, collect_col(0, 10, 20, .72f * a));
    collect_text(dl, big, 38 * u, t, collect_col(238, 250, 255, a), 0, 0, name);
    bool done = at->state == PLACE_DONE;
    const Kind &k = kinds[at->kind];
    collect_text(dl, small, 30 * u, ImVec2(t.x, t.y + 42 * u), done ? collect_col(176, 190, 198, a) : collect_col(k.r, k.g, k.b, a), 0, 0, state);
}

#define STRIP_STEP 84.f  // from an icon to the next
#define STRIP_UP 58.f    // their centres, over the map's lower edge
static float g_prompt_room;
float map_atlas_prompt_room(void) { return g_prompt_room; }

// The strip: an entry for each kind, then what is drawn of them. sel: the chosen one, named above the strip
static void draw_strip(ImDrawList *dl, const CollectPlace *p, int n, int sel, bool keyboard, float cx, float bottom, float u, float a) {
    const float step = STRIP_STEP * u, half = (ATLAS_KINDS + 1) * step * .5f, y = bottom - STRIP_UP * u, r = 34 * u;
    collect_haze(dl, ImVec2(cx - half, y - 74 * u), ImVec2(cx + half, y + 30 * u), 34 * u, collect_col(0, 10, 20, .92f * a));
    char title[160];
    const ImU32 cyan = collect_col(120, 225, 255, a), pale = collect_col(238, 250, 255, a);
    for (int i = 0; i <= ATLAS_KINDS; i++) {
        ImVec2 c(cx - half + (i + .5f) * step, y);
        bool on = i == ATLAS_KINDS || kind_shown(i);
        dl->AddCircleFilled(c, r, collect_col(6, 20, 30, .85f * a), 32);
        if (i == sel) dl->AddCircle(c, r + 3 * u, cyan, 36, 4 * u);
        if (i == ATLAS_KINDS) {  // (all: a check and a dot; what is left: the dot alone)
            const bool all = !g_settings.map_atlas_left;
            dl->AddCircleFilled(ImVec2(c.x + (all ? 13 : 0) * u, c.y), 8 * u, pale, 16);
            if (all) collect_check(dl, ImVec2(c.x - 11 * u, c.y), 9 * u, collect_col(176, 190, 198, a), 4 * u);
        } else {
            const Kind &k = kinds[i];
            k.icon(dl, c, 17 * u, on ? collect_col(k.r, k.g, k.b, a) : collect_col(110, 122, 130, .8f * a));
            if (!on) dl->AddLine(ImVec2(c.x - 21 * u, c.y + 21 * u), ImVec2(c.x + 21 * u, c.y - 21 * u), collect_col(200, 210, 216, a), 4 * u);
        }
    }
    for (int d = -1; d <= 1; d += 2) {  // (the d-pad's left and right; with a keyboard, its two arrow keys)
        float x = cx + d * (half + (keyboard ? 30 : 18) * u), k = keyboard ? .6f : 1;
        ImVec2 t[3] = {ImVec2(x + d * 15 * k * u, y), ImVec2(x, y - 14 * k * u), ImVec2(x, y + 14 * k * u)};
        if (keyboard) {
            ImVec2 c(x + d * 4 * u, y);
            dl->AddRectFilled(ImVec2(c.x - 18 * u, c.y - 18 * u), ImVec2(c.x + 18 * u, c.y + 18 * u), cyan, 6 * u);
        }
        dl->AddTriangleFilled(t[0], t[1], t[2], keyboard ? collect_col(4, 22, 34, a) : cyan);
    }
    if (sel == ATLAS_KINDS)
        snprintf(title, sizeof title, "%s", tr(g_settings.map_atlas_left ? "Only what is left" : "Done and left"));
    else {
        int all = 0, done = 0;
        for (int i = 0; i < n; i++)
            if (p[i].kind == sel && place_reached(p[i])) all++, done += p[i].state == PLACE_DONE;
        snprintf(title, sizeof title, "%s  %d / %d", tr(kinds[sel].many), done, all);
    }
    ImFont *font = collect_font(title, nullptr);
    float w = font->CalcTextSizeA(36 * u, FLT_MAX, 0, title).x;
    collect_text(dl, font, 36 * u, ImVec2(cx - w * .5f, y - 84 * u), pale, 0, 0, title);
}

void map_atlas_draw(ImGuiIO &io, const CollectMapView &v, bool ready) {
    static float alpha;
    static CollectPlace places[2400];  // (900 Koroks, 120 shrines, 84 mini-bosses, 1168 chests, 48 of the rest)
    static int n;
    static uint64_t taken;
    uint64_t pressed = presses(), now = SDL_GetTicks();
    const bool keyboard = glyphs_icons() == ICONS_KEYBOARD;
    if (v.stamps) pressed = 0, ready = false;  // (the choice of a stamp is over the map, with the same buttons)
    // (a button of its own for the controller: input.c recompute_pad has it, and D-pad Down doesn't open it then)
    if ((pressed >> BIND_DOWN & 1) && g_bind_pad[BIND_MAP_PLACES] == BIND_FOLLOW) map_strip_act(STRIP_OPEN);
    else if (map_strip_open() && ready && (pressed & (1ull << BIND_LEFT | 1ull << BIND_RIGHT)))
        map_strip_act(pressed >> BIND_RIGHT & 1 ? STRIP_NEXT : STRIP_PREV);
    else if (map_strip_open() && ready && (pressed >> BIND_UP & 1)) map_strip_act(STRIP_SWITCH);
    if (unsigned items = map_strip_switched()) {
        g_settings.map_atlas_off ^= items & ((1u << ATLAS_KINDS) - 1);
        if (items >> ATLAS_KINDS & 1) g_settings.map_atlas_left = !g_settings.map_atlas_left;
        settings_save();
    }
    const bool open = map_strip_open();
    float s = fminf(io.DisplaySize.x / 1280.f, io.DisplaySize.y / (720.f + 2 * output_ui_extra_y())), u = s * .5f;
    float cx = io.DisplaySize.x * .5f, cy = io.DisplaySize.y * .5f, dt = fminf(fmaxf(io.DeltaTime, 0), 1 / 30.f);
    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    // The prompts: D-pad Down and Up as the game's icons, which follow the bindings; a key or button by its name when it
    // isn't theirs: the opening one of its own, and Enter for a keyboard
    const int dev = keyboard ? BIND_DEV_KEY : BIND_DEV_PAD;
    const char *key = nullptr;
    if ((keyboard ? g_bind_key : g_bind_pad)[BIND_MAP_PLACES] != BIND_FOLLOW) {
        int host = bind_host(dev, BIND_MAP_PLACES, false);
        if (host < (keyboard ? 1 : 0)) host = bind_host(dev, BIND_MAP_PLACES, true);
        key = tr(keyboard ? bind_key_label(host) : bind_pad_label(host, glyphs_pad_family()));
    }
    auto opens = [](int host) { return bind_host(BIND_DEV_KEY, BIND_MAP_PLACES, false) == host || bind_host(BIND_DEV_KEY, BIND_MAP_PLACES, true) == host; };
    ImVec4 box(0, 0, -1, 0);
    float right = v.stamps ? 0 : collect_prompt(dl, v, cx, cy, s, u, tr("Places"), BIND_DOWN, "\xee\x81\xa1", 0, key,  // (U+E061: D-pad Down)
                                 map_strip_over() == STRIP_PROMPT, &box);
    g_prompt_room = right;
    if (open && !v.stamps) collect_prompt(dl, v, cx, cy, s, u, tr("On / Off"), BIND_UP, "\xee\x81\xa0", right,  // (U+E060: D-pad Up)
                             keyboard && !opens(SDL_SCANCODE_RETURN) ? "Enter" : nullptr);  // i18n-skip: a key's name, as nvn/glyphs.c has it
    StripView view = {-ATLAS_KINDS * STRIP_STEP * .25f, -v.half[1] + STRIP_UP * .5f, STRIP_STEP * .5f,
                      {(box.x - cx) / s, (cy - box.w) / s, (box.z - cx) / s, (cy - box.y) / s}, ready, v.stamps};
    map_strip_frame(&view);
    alpha = fminf(fmaxf(alpha + (ready && open ? dt : -dt) / .15f, 0), 1);
    if (alpha <= 0) return;
    if (!taken || now - taken > 250) n = collectibles_places(places, (int)(sizeof places / sizeof *places)), taken = now;
    ImVec2 lo(cx - v.half[0] * s, cy - v.half[1] * s), hi(cx + v.half[0] * s, cy + v.half[1] * s);
    dl->PushClipRect(lo, hi, true);
    (v.zoom < SINGLE_ZOOM ? draw_cells : draw_singles)(dl, places, n, v, cx, cy, s, u, lo, hi, alpha);
    draw_strip(dl, places, n, map_strip_chosen(), keyboard, cx, hi.y, u, alpha);
    dl->PopClipRect();
    int region = collectibles_region_at(v.cursor[0], v.cursor[1]);
    CollectCounts c;
    if (region >= 0 && collectibles_counts(region, &c) && (c.tower || g_settings.map_atlas_all)) {
        bool shown[COLLECT_KINDS];
        for (int k = 0; k < COLLECT_KINDS; k++) shown[k] = kind_shown(k);
        c.shrines_found = c.shrines_cleared;  // (done, here, is cleared)
        collect_panel(dl, region, c, cx + 420 * u, lo.y + 10 * u, u, alpha, shown);
    }
}
