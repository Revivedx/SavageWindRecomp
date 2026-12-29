// Video > Draw distance (settings.h DRAWDIST_*): how far from the camera the game keeps the actors placed on the map,
// draws its grass and its distant trees. Original leaves every one of the game's values untouched.
//
// Actors.
// Every placed actor (trees, bushes, rocks, buildings, enemies, and the full model of a building that has a "_Far"
// version) exists only within its traverse distance of the camera: the actor's traverseDist from ActorInfo (100 when it
// has none) times a scale that is 1 in the released game (tools/patches.py _traverse_scale). Beyond it a building
// shows its "_Far" model and a tree the terrain's distant trees, or nothing. A longer draw distance multiplies that
// scale: the game itself creates the actors further out and keeps them there, with the same rules as at its own
// distances. Original returns the game's value untouched.
//
// Only the far models (a distance of FAR_DIST or more of their own: "_Far" buildings, Hyrule Castle, the mountains'
// rock models) go past FAR_DIST; everything else stops there. Actors with a nearer distance of their own, made beyond
// it, crashed the game while it loaded the world (2x: distances of 1000-2000 m taken to 2000-4000 m, at the Great
// Plateau; 2x capped at 2000 m, and 2x of only the 2000 m-and-more ones, both loaded and played). The far models go
// 1.5x out at most until 2026-12-23: at 2x, buildings far off flickered and whole blocks of them went missing (Tabantha,
// user play test 2026-10-29). That was before the lists had room for every object (#1556, rt_placement_cap): with it,
// Savage has them at 2x (FAR_SAVAGE, user play test 2026-12-22).
//
// High's factor for the nearer actors, 1.6, was the highest that kept every actor in round 3 (2026-10-29: a copy of a 100%
// save warped to Kakariko, Hyrule Castle's front, Korok Forest, Lurelin, Hateno and Gerudo Town, walking and turning
// for 4700 frames). Past it the game leaves actors out, silently: at the castle's front its wall and banners were
// missing at 1.75x (twice), 2x (twice), 2.25x and 4x, and there at 1x, 1.5x (twice) and 1.6x (twice). Further out it
// crashed while it loaded the world (a null call from 1.9.0 0x7001405cd8, or an access to 0): 2.5x at Gerudo Town,
// 3x at Korok Forest and Gerudo Town, 4x at Kakariko, Hateno and Gerudo Town; 2.25x loaded everywhere.
//
// The nearer actors also stop at NEAR_MAX (#384, #453: rock edges and a Korok's statues missing at High in dense
// places). What drops them is the number of long-range actors, not one distance: at 1.75x in front of the castle,
// with the nearer actors held to 1000 or 1250 m the wall and banners were there, at 1312 m the banners went, from
// 1375 m both. The game's lists there were all under capacity (the placement manager's near lists 3900 and 4060,
// its placed actors 3874 of 6000, resource heaps far from full); what ran out was the renderer of the placed models
// without an actor, 3400 of them (#1556, rt_placement_cap: it has room for twice as many now). NEAR_MAX
// was 1250 m until bushes popped in near and far at High around Rito Village, and only at High (user play test
// 2026-11-05): 1000 m made it rarer, and so did leaving actors under 300 m at the game's distance, about as
// much. 1000 m keeps the whole factor for anything whose own distance is under 1000 / factor (about 830 m at
// High): trees, rocks, enemies and most buildings.
//
// Grass (tools/patches.py _grass_range, _grass_fade, _grass_blade_*). Each layer (blades: 3 m cells in a 47-cell grid,
// +-69 m; crossed quads: 10 m cells, 59-cell grid, +-290 m) makes grass in the cells of a region in front of the
// camera (blades about 24 m in play, crossed quads 120 m), lists them nearest first (blades: at most 512, crossed quads
// 768), and draws them fading by distance (blades out to about 21.5 m, crossed quads about 46 m). The crossed quads'
// region already reaches past their fade, so only their fade goes further. The blades need both, and their region is
// bounded by their list (holes in the grass by Link when it fills), so their factor follows how full it is. At High
// the blades also get 512 draw slots and a cone-shaped region past the game's own near part, which lets them reach
// about 2.45x (their fade out to about 53 m) within the same list. Every pass that walks the slots goes to the last
// one: the per-frame one that points each slot at this frame's half of its shader block stopped at the 256th, and the
// cells past it flickered at High (round 4, user play test 2026-10-29).
//
// Distant trees (tools/patches.py _tree_ranges): the terrain's far trees fade in where the actor trees end, at the
// actors' factor (the game's hand-off, half way through that fade), and end and fade out the far models' factor times
// further out.
//
// The terrain's own detail levels are not changed: no distance picks them. Its heights and materials come from square
// maps around the camera (tera::ApertureMaps), 16000 m to 31 m, each half the size of the one before with as many
// texels, and its mesh follows them.
//
// (tests) SAVAGEWIND_TRAVERSE_SCALE=<x>: this factor instead of the setting's; SAVAGEWIND_FAR_SCALE=<x>: the far
// models' and the distant trees' factor; SAVAGEWIND_GRASS_BLADES / _QUADS=<x>: the grass layers' factors;
// SAVAGEWIND_GRASS_PROBE=1: their numbers in the log; SAVAGEWIND_DRAWDIST_AT=<frame>:<level>,...: levels in one run.
// SAVAGEWIND_NEAR_MAX=<m>: the nearer actors' cap; SAVAGEWIND_NEAR_MIN=<m>: actors nearer than it at the game's distance.
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "game_sites.h"
#include "hle.h"
#include "settings.h"

#define FAR_DIST 2000.0f  // (metres)
#define NEAR_MAX 1000.0f  // (metres: the nearer actors' scaled distance at most)
#define FAR_SAVAGE 2.0f
#define FAR_MAX 1.5f  // (the far models with a factor that isn't a level's: SAVAGEWIND_TRAVERSE_SCALE)
#define PLACEMENT_ROOM 2  // (rt_placement_cap: at least)
#define PLACEMENT_FADE 1.0f  // (seconds: rt_placement_fade)
// (Video > Fixed high LOD, removed: it took the far models to 1.5x and the actors to at least High's, and the game
// then left actors out: rocks and houses by Rito Village (#1311), the Final Trial's placements (#1362), the rocks next
// to Link by Vah Rudania (#1395).)

// (tests) SAVAGEWIND_DRAW_TRIAL=<n>: rows of distances to compare in play, F3 and F4 for the row before and the next
// (runtime/ui/menu.mm). A row's 0 is what the level gives, its fade is in seconds (0: the game's).
typedef struct { const char *name; int level; float factor, far, near_max, fade; } DrawTrial;
static const DrawTrial k_trials[] = {
    {"1 Original", DRAWDIST_ORIGINAL, 0, 0, 0, 0},
    {"2 Savage as in 0.7.2", DRAWDIST_HIGH, 0, 1.5f, 0, 0},
    {"3 = 2 + objects fade in", DRAWDIST_HIGH, 0, 1.5f, 0, PLACEMENT_FADE},
    {"4 Savage", DRAWDIST_HIGH, 0, 0, 0, PLACEMENT_FADE},
    {"5 Everything at 2x", DRAWDIST_HIGH, 2, 2, 1500, PLACEMENT_FADE},
};
#define TRIALS ((int)(sizeof k_trials / sizeof *k_trials))
static _Atomic int g_trial = -2;
static const DrawTrial *trial(void) {
    int t = atomic_load_explicit(&g_trial, memory_order_relaxed);
    if (t == -2) {
        const char *e = getenv("SAVAGEWIND_DRAW_TRIAL");
        t = e && atoi(e) >= 1 && atoi(e) <= TRIALS ? atoi(e) - 1 : -1;
        atomic_store(&g_trial, t);
    }
    return t >= 0 ? &k_trials[t] : NULL;
}
const char *draw_trial_step(int by) {  // the row now in use; NULL: not a trial run
    if (!trial()) return NULL;
    int t = (atomic_load(&g_trial) + by + TRIALS) % TRIALS;
    atomic_store(&g_trial, t);
    LOG("[draw distance] trial row: %s\n", k_trials[t].name);
    return k_trials[t].name;
}

// the level in use: the setting's, or (tests) SAVAGEWIND_DRAWDIST_AT=<script frame>:<level 0-3>,... from that frame of
// SAVAGEWIND_SCRIPT_CLOCK on, so one run (one weather, one camera) shows several levels
static int level(void) {
    static const char *at;
    static int init, forced = -1;
    if (!init) init = 1, at = getenv("SAVAGEWIND_DRAWDIST_AT");
    if (at && *at) {
        extern uint64_t framepace_script_now(void);
        char *end;
        unsigned long long fr = strtoull(at, &end, 10);
        if (*end == ':' && framepace_script_now() >= fr) {
            forced = (int)strtol(end + 1, &end, 10);
            at = *end == ',' ? end + 1 : end;
        }
    }
    if (trial()) return trial()->level;
    return forced >= 0 ? forced : g_settings.draw_distance;
}

// The nearer actors' factors were 1.5 and 1.6 until 2026-10-30: at Rito Village, a denser place than the six of round
// 3, the game then left the entrance bridge, its rocks and the houses out (only the far model of the cliffs was drawn,
// right next to Link). Walking onto that bridge from a save there (High's other factors kept): 1.1, 1.25 and 1.4 kept
// them, 1.5 and 1.6 did not. Medium 1.15 and High 1.3 (the user's choice) kept a margin under that, until High left
// out the wooden bridge with lanterns east of the village and its Rito NPC (user play test 2026-11-05, at
// -3421.5, 251, -1871.9): there 1.1, 1.2 and 1.25 kept them and 1.3 did not. High was 1.2 then, until the bushes
// on the islands outside Rito Village still vanished at close range at 1.2 and not at Medium's 1.15 (#1311, 2026-11-29):
// High's actors (and with them the far models) were Medium's 1.15 from then on. What dropped them was the map's lists
// being full, near Link or not: a save by Rito's bridge has 4558 objects in range at 1.5 when it loads (2628 a moment
// later), and at the game's sizes the bridge 9 m away was not drawn; by Vah Rudania (#1395) 28 of the 131 objects
// within 500 m were. With the room rt_placement_cap gives them (#1556) both are whole, and High is 1.5 again: the
// menu's "Savage".
// Potato (Alpha 5): nearer than on the console, for weak PCs, where the render thread's draws are the limit. 0.6 of the
// game's distances for the actors and the grass, 0.75 for the far models and the distant trees (RTX 3060 limited to
// 4 cores at 1280x720: Rito 101 -> 120 fps, the castle 148 -> 190-200, Kakariko 148 -> 159, Korok Forest 181 -> 197).
static const float k_factor[DRAWDIST_COUNT] = {1.0f, 1.15f, 1.5f, 0.6f};  // (DRAWDIST_*)
#define POTATO_FAR 0.75f

float draw_distance_factor(void) {
    static float env = -1;
    if (env < 0) {
        const char *s = getenv("SAVAGEWIND_TRAVERSE_SCALE");
        float f = s ? (float)atof(s) : 0;
        env = f >= 0.25f && f <= 8.0f ? f : 0;
    }
    if (env > 0) return env;
    if (trial() && trial()->factor > 0) return trial()->factor;
    int d = level();
    float f = d > DRAWDIST_ORIGINAL && d < DRAWDIST_COUNT ? k_factor[d] : 1.0f;
    return f;
}

// the far models' and the distant trees' factor: the actors' one, and further at Savage
static float far_factor(void) {
    static float env = -1;
    if (env < 0) {
        const char *s = getenv("SAVAGEWIND_FAR_SCALE");
        float f = s ? (float)atof(s) : 0;
        env = f >= 0.25f && f <= 8.0f ? f : 0;
    }
    if (env > 0) return env;
    if (trial() && trial()->far > 0) return trial()->far;
    static int scaled = -1;
    if (scaled < 0) scaled = getenv("SAVAGEWIND_TRAVERSE_SCALE") != NULL;
    if (!scaled) {
        if (level() == DRAWDIST_POTATO) return POTATO_FAR;
        if (level() == DRAWDIST_HIGH) return FAR_SAVAGE;
    }
    float f = draw_distance_factor();
    return f > FAR_MAX ? FAR_MAX : f;
}

// The grass's own factors, by layer (1: the game's own; see the top).
// - Blades: their near region (the cells that get grass made and drawn) and their fade, at most these factors, and
//   only while their cell list has room: it holds 512 cells (inline in their manager, +0x878), the game's own play
//   fills 335-342 of it at the Great Plateau and in Hyrule Field, and a full list leaves holes in the grass by Link
//   (seen at 3x). The factor in use follows the list (blades_factor).
// - Crossed quads: their fade only. Their region (about 120 m in play) already holds the cells, and its list is full
//   in the game's own play (718-768 of 768).
static const float k_blades[DRAWDIST_COUNT] = {1.0f, 1.15f, 2.5f, 0.6f};  // (DRAWDIST_*)
static const float k_quads[DRAWDIST_COUNT] = {1.0f, 1.6f, 2.5f, 0.6f};
#define BLADE_LIST 512
#define BLADE_LIST_HIGH 485  // (listed cells past this: the factor goes down)
#define BLADE_LIST_LOW 455   // (below this: back up towards the level's)

// (tests) SAVAGEWIND_GRASS_BLADES=<x>, SAVAGEWIND_GRASS_QUADS=<x>: these factors instead of the setting's
static float env_factor(const char *name, float *cache) {
    if (*cache < 0) {
        const char *s = getenv(name);
        float f = s ? (float)atof(s) : 0;
        *cache = f >= 0.25f && f <= 8.0f ? f : 0;
    }
    return *cache;
}
static int grass_level(void) {
    switch (g_settings.grass_distance) {
    case GRASS_DIST_POTATO: return DRAWDIST_POTATO;
    case GRASS_DIST_ORIGINAL: return DRAWDIST_ORIGINAL;
    case GRASS_DIST_MEDIUM: return DRAWDIST_MEDIUM;
    case GRASS_DIST_HIGH: return DRAWDIST_HIGH;
    default: return level();
    }
}

static float grass_target(int quads) {
    static float env[2] = {-1, -1};
    float e = env_factor(quads ? "SAVAGEWIND_GRASS_QUADS" : "SAVAGEWIND_GRASS_BLADES", &env[quads]);
    if (e > 0) return e;
    int d = grass_level();
    return d > DRAWDIST_ORIGINAL && d < DRAWDIST_COUNT ? (quads ? k_quads : k_blades)[d] : 1.0f;
}

static int grass_probe(void) {  // (tests) SAVAGEWIND_GRASS_PROBE=1: the grass layers' numbers in the log
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_GRASS_PROBE") != NULL;
    return on;
}

// The blades' factor in use this frame: set once a frame by their fade store (grass_fade, which runs before their view
// context in the same update), from the level's target and how full their list was last frame: it climbs slowly
// while the list has room, drops fast when it nears full, and starts from the game's own where there is no grass (an
// empty list says nothing about how full the next field's would be).
static float g_blades = 1.0f;

// A view much wider than 16:9 (32:9, or 21:9 with Wide view) fills the list even with the game's own region: the
// grid's cells are listed in their scan order, so the ones past the 512th were left out wherever they were, near Link
// too, and grass came and went close by as the camera turned (#1537). While the list nears full with the factor at
// the game's own, cells further than g_list_r are not listed, so the near ones always fit; it shrinks from the
// furthest listed cell while the list is full and grows back slowly, and off (LIST_R_OFF) the game's own, bit for bit.
#define LIST_R_OFF 1.0e9f
#define LIST_R_MIN 12.0f
static float g_list_r = LIST_R_OFF;

static void list_guard(uint64_t mgr, uint32_t listed) {
    if (listed >= BLADE_LIST_HIGH && g_blades < 1.02f) {  // (the factor first: it nears the game's own)
        float r = g_list_r;
        if (r >= LIST_R_OFF) {  // (the furthest cell listed: u16 cell, u16 squared distance in m^2 each)
            const uint32_t *m = (const uint32_t *)(uintptr_t)mgr;
            uint32_t fl = 0;
            for (uint32_t i = 0; i < listed && i < BLADE_LIST; i++) { uint32_t d = m[0x878 / 4 + 1 + i] >> 16; if (d > fl) fl = d; }
            r = sqrtf((float)fl);
        }
        r *= 0.95f;
        g_list_r = r < LIST_R_MIN ? LIST_R_MIN : r;
    } else if (listed < BLADE_LIST_LOW && g_list_r < LIST_R_OFF) {
        g_list_r += 0.25f;
        if (g_list_r > 300.0f) g_list_r = LIST_R_OFF;
    }
}

static void blades_factor(uint64_t mgr) {
    float target = grass_target(0);
    uint32_t listed = *(const uint32_t *)(uintptr_t)(mgr + 0x878);  // (last frame's: the update clears it later)
    if (target == 1.0f) { g_blades = 1.0f; list_guard(mgr, listed); return; }  // (Original)
    if (getenv("SAVAGEWIND_GRASS_NOGUARD")) { g_blades = target; return; }  // (tests: the target, list or not)
    float f = g_blades < 1.0f ? 1.0f : g_blades;
    if (listed == 0) f = 1.0f;
    else if (listed >= BLADE_LIST_HIGH) f = 1.0f + (f - 1.0f) * 0.8f;
    else if (listed < BLADE_LIST_LOW && g_list_r >= LIST_R_OFF) f += 0.005f;
    if (f > target) f = target;
    g_blades = f;
    list_guard(mgr, listed);
}

// The blades' region is two slabs along the view (near, far), each as wide as the view is at its end. Grown 2.5 times
// it lists more cells than their list holds, so at High the part past the game's own near distance is a cone instead,
// CONE_WIDEN times as wide as the view (tan(fovy / 2) x aspect) plus CONE_MARGIN m (rt_grass_blade_lateral).
#define CONE_WIDEN 1.0f
#define CONE_MARGIN 4.0f
#define CONE_AHEAD 6.0f  // (the far part keeps this much past the near one: cells made just before they are needed)
static int g_cone;
static float g_cone_from, g_cone_to, g_cone_k;

// a blade cell's distance from the view's axis is checked against `lim` (part 0 near, 1 far: its half width + 1.5 m):
// x, z the cell's offset from the camera, d2 its squared distance, a, b the view direction (float bits) -> the half
// width to use. The far part, which lists cells ahead of the near one to make them early, keeps only CONE_AHEAD m.
float rt_grass_blade_lateral(int part, float lim, float x, float z, float d2, uint32_t a_bits, uint32_t b_bits) {
    if (!g_settings.grass) return -1.0f;  // (never inside: grass off)
    if (g_list_r < LIST_R_OFF && d2 > g_list_r * g_list_r) return -1.0f;  // (the list's guard, list_guard)
    if (!g_cone || d2 <= g_cone_from * g_cone_from) return lim;  // (Original, Medium, and the game's own near cells)
    float ahead = g_cone_to + CONE_AHEAD;
    if (part == 1 && d2 > ahead * ahead) return -1.0f;  // (never inside)
    union { uint32_t u; float f; } a = {.u = a_bits}, b = {.u = b_bits};
    float axis = a.f * x + b.f * z;  // (along the view; the half width is |a z - b x|)
    float w = axis * g_cone_k + CONE_MARGIN;
    return w < lim ? w : lim;
}

// the grass's view context (x2 the camera, s3 the layer's cell size: blades 3 m, crossed quads 10 m): s0 the least
// tan(fovy / 2) it takes (tan(10 deg)) and its two screen-size limits (float bits), as the game passes them; the
// region its cells are made in reaches 1 / (max(tan, s0) * limit) -> 1 when they change. For the blades the limits go
// down by their factor and s0 up by it: the near region reaches that many times further in a normal view, and the
// furthest one (a narrow view) stays the game's own, inside their grid.
int rt_grass_range(uint64_t cam, uint32_t cell_bits, uint32_t *s0, uint32_t *a, uint32_t *b) {
    union { uint32_t u; float f; } cell = {.u = cell_bits};
    int quads = !(cell.f < 5);
    if (grass_probe()) {
        static long n;
        if ((++n & 511) < 2) {
            union { uint32_t u; float f; } x = {.u = *s0}, p = {.u = *a}, q = {.u = *b};
            float t = *(float *)(uintptr_t)(cam + 0x134), tt = t > x.f ? t : x.f;
            LOG("[grass] %s: tan(fovy/2) %g, region %g m (the game's), furthest %g m\n", quads ? "crossed quads" : "blades",
                t, 1 / (tt * p.f) - 1 / (tt * q.f), 1 / (x.f * p.f));
        }
    }
    if (!g_settings.grass || (quads && !g_settings.grass_quads)) {
        if (!quads) g_cone = 0;
        *a = *b = 0x49742400;  // 1e6f: shrink grass region to 0 m
        return 1;
    }
    float f = quads ? 1.0f : g_blades;
    if (!quads) {  // (the blades' cone, for rt_grass_blade_lateral: at High only, past the game's own near distance)
        union { uint32_t u; float f; } x = {.u = *s0}, p = {.u = *a}, q = {.u = *b};
        float tn = *(float *)(uintptr_t)(cam + 0x134), asp = *(float *)(uintptr_t)(cam + 0x12c);
        float tt = tn > x.f ? tn : x.f;
        g_cone = f > 1.0f && grass_level() == DRAWDIST_HIGH && !getenv("SAVAGEWIND_GRASS_NOCONE");
        g_cone_from = 1 / (tt * p.f) - 1 / (tt * q.f);  // (the game's near distance this frame)
        g_cone_k = tn * (asp > 0 ? asp : 1.0f) * CONE_WIDEN;
    }
    if (f == 1.0f) return 0;  // (Original, and the crossed quads: the game's own)
    union { uint32_t u; float f; } t = {.u = *s0};
    if (t.f > 0 && t.f < 3.0e38f) t.f *= f;
    *s0 = t.u;
    uint32_t *v[2] = {a, b};
    for (int i = 0; i < 2; i++) {
        union { uint32_t u; float f; } x = {.u = *v[i]};
        if (x.f > 0 && x.f < 3.0e38f) x.f /= f;  // (0 or less, or FLT_MAX: the game's "no limit")
        *v[i] = x.u;
    }
    if (!quads) {  // (the near part's distance now, for the far part's cut)
        union { uint32_t u; float f; } x = {.u = *s0}, p = {.u = *a}, q = {.u = *b};
        float tn = *(float *)(uintptr_t)(cam + 0x134), tt = tn > x.f ? tn : x.f;
        g_cone_to = 1 / (tt * p.f) - 1 / (tt * q.f);
    }
    return 1;
}

// a grass layer's fade scale (float bits; its fades go as 1 / (k * distance)) as the game stores it once a frame (x: its
// manager) -> the one to store: k / the layer's factor, so its grass fades that many times further out
static uint32_t grass_fade(uint64_t mgr, uint32_t k, int quads) {
    if (!quads) blades_factor(mgr);
    float f = quads ? grass_target(1) : g_blades;
    if (grass_probe()) {
        static long n[2];
        if ((++n[quads] & (getenv("SAVAGEWIND_GRASS_PROBE_ALL") ? 0 : 255)) == (getenv("SAVAGEWIND_GRASS_PROBE_ALL") ? 0 : 1)) {
            const uint32_t *m = (const uint32_t *)(uintptr_t)mgr;
            // (each list entry: u16 cell, u16 squared distance in m^2; the furthest one of each list)
            uint32_t dl = quads ? 0x288 : 0x68, ll = quads ? 0xe98 : 0x878, nd = m[dl / 4], nl = m[ll / 4], fd = 0, fl = 0;
            for (uint32_t i = 0; i < nd && i < 1024; i++) { uint32_t d = m[dl / 4 + 1 + i] >> 16; if (d > fd) fd = d; }
            for (uint32_t i = 0; i < nl && i < 1024; i++) { uint32_t d = m[ll / 4 + 1 + i] >> 16; if (d > fl) fl = d; }
            if (quads) LOG("[grass] crossed quads: %u cells drawn (furthest %.0f m), %u listed (of 768, furthest %.0f m), "
                           "factor %g\n", nd, sqrt((double)fd), nl, sqrt((double)fl), f);
            else {
                // (the draw slots, 0x78 bytes each at +0x37388: +0x41 the half of their shader block in use; slots
                // the per-frame pass skipped keep another half than slot 0's)
                const uint8_t *slots = *(const uint8_t *const *)(uintptr_t)(mgr + 0x37388);
                uint32_t ns = m[0x37380 / 4], stale = 0;
                for (uint32_t i = 1; slots && i < nd && i < ns; i++) stale += slots[i * 0x78 + 0x41] != slots[0x41];
                LOG("[grass] blades: %u cells drawn (of %u, furthest %.0f m, %u on another half), %u listed (of %d, "
                    "furthest %.0f m), factor %g (level's %g), list guard %g m\n", nd, ns, sqrt((double)fd), stale, nl,
                    BLADE_LIST, sqrt((double)fl), f, grass_target(0), g_list_r < LIST_R_OFF ? g_list_r : 0.0f);
            }
        }
    }
    if (!g_settings.grass || (quads && !g_settings.grass_quads)) return 0x49742400;  // 1e6f: fade out immediately
    if (f == 1.0f) return k;  // (Original: the game's own, bit for bit)
    union { uint32_t u; float f; } x = {.u = k};
    if (x.f > 0 && x.f < 3.0e38f) x.f /= f;
    return x.u;
}
// The blades' draw slots, made once when the grass is set up at boot (the game's 256). At High (Draw distance's or
// Grass distance's) there are 512, for a region up to 2.5 times the game's; the two passes that stop at the 256th cell
// stop at the last slot instead.
// (Original and Medium: the game's 256 and 255, so a game started at those levels draws as the game does.)
#define BLADE_SLOTS_HIGH 512
static uint32_t g_blade_slots = 0x100;
uint32_t rt_grass_blade_slots(uint32_t game) {
    const char *e = getenv("SAVAGEWIND_GRASS_SLOTS");  // (tests: this many instead)
    g_blade_slots = e && atoi(e) >= 16 && atoi(e) <= 4096 ? (uint32_t)atoi(e) :
                    level() == DRAWDIST_HIGH || grass_level() == DRAWDIST_HIGH ? BLADE_SLOTS_HIGH : game;
    if (g_blade_slots != game) LOG("[draw distance] grass blades: %u draw slots (game %u)\n", g_blade_slots, game);
    return g_blade_slots;
}
uint32_t rt_grass_blade_cap(void) { return g_blade_slots - 1; }

// Cut grass off (discussion 1921): a change to the grass (tools/patches.py _grass_cut) that is a cut no longer writes the
// grass itself; the rest of what the request does stays the game's. Kinds seen in play: 1 a cut (swords, bombs), 2 round
// what comes near, 4 steps and fire (bends or scorches it, both left alone). 8, a 10 m trail behind something that
// moves, is only read in the code: the game treats it as a cut (0x7001493d0c), so it counts as one here.
// SAVAGEWIND_LOG_GRASS=1 logs every request.
void rt_grass_cut(uint64_t req) {
    uint32_t kind = LD32(req);
    static int log = -1;
    if (log < 0) log = getenv("SAVAGEWIND_LOG_GRASS") != NULL;
    if (log) {
        float r, m; uint32_t a = LD32(req + 0x10), b = LD32(req + 0x14);
        memcpy(&r, &a, 4), memcpy(&m, &b, 4);
        LOG("[grass] kind %u radius %.2f amount %.2f flags %08x force %u\n", kind, r, m, LD32(req + 0x18), LD8(req + 0x1c));
    }
    if (!g_settings.cut_grass && (kind == 1 || kind == 8)) ST8(req + 0x18, 0);
}
// ... and the per-frame pass that points each slot at this frame's half of its shader block (tools/patches.py
// _grass_blade_cap_swap): every slot, or a slot past the 256th keeps another frame's half and its cell flickers.
// (tests) SAVAGEWIND_GRASS_OLDSWAP=1: the game's 256 there, as round 3 had it.
uint32_t rt_grass_blade_swap_cap(void) {
    static int old = -1;
    if (old < 0) old = getenv("SAVAGEWIND_GRASS_OLDSWAP") != NULL;
    return old ? 0xff : g_blade_slots - 1;
}

uint32_t rt_grass_fade_blades(uint64_t mgr, uint32_t k) { return grass_fade(mgr, k, 0); }
uint32_t rt_grass_fade_quads(uint64_t mgr, uint32_t k) { return grass_fade(mgr, k, 1); }

// the terrain's distant trees (x0 of their per-frame shader setup): their five ranges at +0x14cb0 (where they fade in,
// that fade, how far they go, the fade out, where their blocks change detail) from the game's values times the
// factor. The game writes them again as it plays (about twice a frame in play; the end distance is 4000 m, sometimes
// 4444.5), so ranges that aren't the ones last set here are the game's new ones and are scaled again. (Each object
// keeps its own: one object's ranges are never taken from another's, already scaled ones.)
void rt_tree_ranges(uint64_t tree) {
    static struct { uint64_t obj; float game[5], set[5]; } t[4];
    static int n, next;
    static float logged = 1.0f;
    float *r = (float *)(uintptr_t)(tree + 0x14cb0);
    int i = 0;
    while (i < n && t[i].obj != tree) i++;
    if (i == n) {
        i = n < 4 ? n++ : next++ & 3;
        t[i].obj = tree;
        memcpy(t[i].game, r, sizeof t[i].game);
        memcpy(t[i].set, r, sizeof t[i].set);
    }
    // (each range on its own: the game writes the first three again and leaves the other two, which taken as new here
    //  were scaled again every time, up to infinity)
    for (int k = 0; k < 5; k++)
        if (memcmp(&r[k], &t[i].set[k], sizeof r[k])) t[i].game[k] = t[i].set[k] = r[k];
    // Where they fade in (the first two) stays the game's (100-200 m) at every level. Actor trees made farther out
    // overlap them for longer, but there is always a tree drawn while the game makes the actors entering range a few at
    // a time: with the fade-in moved out with the actors (High: 160-320 m), a tree inside 160 m whose actor was not made
    // yet was not drawn at all, then popped in (the user's play test, #88). How far they go (the last three) takes
    // the far models' factor.
    float f = far_factor(), fnear = 1.0f, want[5];
    static float env_near = -1, env_far = -1;  // (tests) SAVAGEWIND_TREE_NEAR / _FAR=<x>: the first two / last three
    float fn = env_factor("SAVAGEWIND_TREE_NEAR", &env_near), ff = env_factor("SAVAGEWIND_TREE_FAR", &env_far);
    for (int k = 0; k < 5; k++)  // (Original: x 1, the game's own bits)
        want[k] = t[i].game[k] * (k < 2 ? (fn > 0 ? fn : fnear) : (ff > 0 ? ff : f));
    if (!memcmp(want, r, sizeof want)) return;  // (nothing to write)
    memcpy(r, want, sizeof want);
    memcpy(t[i].set, want, sizeof want);
    if (f != logged) LOG("[draw distance] terrain's distant trees: to %.0f m (game %.0f m)\n", want[2], t[i].game[2]);
    logged = f;
}

// How far past the distance where a tree takes its near model it gives it back to the terrain's distant tree
// (tools/patches.py _tree_margin; float bits, dist and the game's 1 m). The camera goes round the player at 5-6 m, so
// turning it moves a tree by up to twice that: the margin is wider than one whole turn. Original: the game's.
#define TREE_MARGIN 16.0f
uint32_t rt_tree_margin(uint32_t dist, uint32_t game) {
    static float env = -1;  // (tests) SAVAGEWIND_TREE_MARGIN=<metres>
    union { uint32_t u; float f; } d = {.u = dist}, m = {.u = game};
    if (env < 0) {
        const char *s = getenv("SAVAGEWIND_TREE_MARGIN");
        env = s ? (float)atof(s) : 0;
        if (!(env >= 0 && env <= 100)) env = 0;
    }
    if (env > 0) m.f = env;
    else if (level() != DRAWDIST_ORIGINAL) m.f = TREE_MARGIN;
    d.f += m.f;
    return d.u;
}

// What Potato brings nearer. Potato kept every actor to 60% of the game's distances, but enemies at that edge stood
// still and took hits without chasing (#1361: the game keeps them farther than it updates them), and Riju never came
// to the lookout post south-east of Gerudo Town for Vah Naboris (#1516, #1519, #954: there at Original, missing at
// Potato with the same save). Quests hang on actors that draw nothing (link tags, areas, event tags) and on the NPCs
// they bring, so only the scenery comes nearer: actors whose name starts with "Obj_", "FldObj_", "TwnObj_" or
// "Item_" (trees, plants, rocks, cliffs, buildings, the plants and fruit to pick: over half of the map's placements
// and nearly all of its draws). Every other actor keeps the game's own distance. The placed actor's object comes
// from the function's entry (tools/patches.py _traverse_entry, x0); its name is its placement data's UnitConfigName, read by the game's own
// al::ByamlIter::tryGetStringByKey on the object's iterator (+0x28), as the placement code reads its other keys. The
// answer is kept per object (a small table by address; a stale slot only picks the distance of another actor).
static _Thread_local Cpu *t_cpu;
static _Thread_local uint64_t t_obj;
void rt_traverse_obj(Cpu *c) { t_cpu = c, t_obj = c->x[0]; }

// The game also searches from the middle of each of the nine 200 m cells around Link, where it places animals and enemies
// by itself (tools/patches.py _placement_cells). It uses the objects up to 100 m from there, but its list, 4096, takes any
// in range: the game's own distances leave out up to 326, 1.5 times them 1728. So at Savage this search keeps the game's:
// it leaves 520 at 1.5 times (Lanayru Tower): why it is not 326 is not known yet.
static _Thread_local bool t_cell;
void rt_placement_cells(Cpu *c, void (*native)(Cpu *)) {
    t_cell = true;
    native(c);
    t_cell = false;
}

enum { GAME_SLOTS = 4096 };
static uint64_t game_key[GAME_SLOTS];
static int8_t game_val[GAME_SLOTS];

static bool traverse_is_scenery(const char *n) {
    static const char *const k[] = {"Obj_", "FldObj_", "TwnObj_", "Item_"};
    for (size_t i = 0; i < sizeof k / sizeof *k; i++)
        if (!strncmp(n, k[i], strlen(k[i]))) return true;
    return false;
}

static bool traverse_is_creature(const char *n) {
    static const char *const k[] = {"Enemy_", "Npc_", "Animal_", "GameRomHorse"};
    for (size_t i = 0; i < sizeof k / sizeof *k; i++)
        if (!strncmp(n, k[i], strlen(k[i]))) return true;
    return false;
}

// The placed actor's class by its name: 1 scenery, 2 a creature (enemies, people, animals), 0 anything else or a
// name that could not be read
static int traverse_class(void) {
    if (!t_cpu || !t_obj || !g_site.byml_get_string || !g_site.byml_sstr_vt) return 0;
    enum { SLOTS = GAME_SLOTS };
    uint64_t *key = game_key;
    int8_t *val = game_val;
    unsigned slot = (unsigned)((t_obj >> 4) * 0x9E3779B1u) % SLOTS;
    if (key[slot] == t_obj) return val[slot];
    static uint64_t text;  // "UnitConfigName" in guest memory
    if (!text) {
        void *p = hle_alloc(32);
        if (!p) return 0;
        memcpy(p, "UnitConfigName", 15);
        text = (uint64_t)(uintptr_t)p;
    }
    static _Thread_local Cpu keep;
    Cpu *c = t_cpu;
    memcpy(&keep, c, sizeof keep);
    uint64_t buf = (c->sp - 0x100) & ~15ull;  // (the key's SafeString, and where the name's address goes)
    *(uint64_t *)(uintptr_t)buf = g_site.byml_sstr_vt + 0x10;
    *(uint64_t *)(uintptr_t)(buf + 8) = text;
    *(uint64_t *)(uintptr_t)(buf + 16) = 0;
    c->sp = buf - 0x40;
    c->x[0] = t_obj + 0x28, c->x[1] = buf + 16, c->x[2] = buf;
    guest_call(c, g_site.byml_get_string);
    bool found = c->x[0] & 1;
    uint64_t name = *(uint64_t *)(uintptr_t)(buf + 16);
    cpu_put_back(c, &keep);
    bool named = found && name >= GUEST_LO && name < GUEST_HI;
    const char *n = named ? (const char *)(uintptr_t)name : "";
    int cls = !named ? 0 : traverse_is_scenery(n) ? 1 : traverse_is_creature(n) ? 2 : 0;
    key[slot] = t_obj, val[slot] = (int8_t)cls;
    static int nlog;
    if (cls == 2 && nlog < 3) nlog++, LOG("[draw distance] creature: %s\n", n);
    return cls;
}

// true: the actor keeps the game's own distance (not scenery, or its name could not be read)
static bool traverse_keeps_game(void) {
    return traverse_class() != 1;
}

RT_ON_RESET(traverse_reset) { t_cpu = NULL, t_obj = 0, t_cell = false; memset(game_key, 0, sizeof game_key); }

// Enemies, people and animals at Medium: CREATURE_FACTOR of the game's distance, the scenery at the level's (at High
// that is further, so they go with it).
// Since Fixed high LOD went (#1395) every actor is at 1.15x, and players saw enemies and people pop in close (#1556).
// The game leaves nearby scenery out once its sorted list of placed actors is long (rocks, houses, walls: #1311,
// #1395), and creatures are few of those; 1.3 is the actors' factor High had before #1311. Further than that and
// enemies are made where the game doesn't update them (#1361). SAVAGEWIND_CREATURE_SCALE=<x>: another factor.
#define CREATURE_FACTOR 1.3f

// the traverse distance scale (float bits) as the game has it, and the actor's own distance (float bits; 0 or less:
// the game takes 100) -> the scale to use
// The game asks for every placed object each time it looks for the ones in range, so at Savage no name is read here (0.7.3
// did, #1947). DragonDropItemTarget, whose list has room for 35, needs none: its distance, 1000 m, is NEAR_MAX already.
uint32_t rt_traverse_scale(uint32_t scale, uint32_t dist) {
    float f = draw_distance_factor();
    if (f == 1.0f) return scale;  // (Original: the game's own, bit for bit)
    if (t_cell && level() == DRAWDIST_HIGH) return scale;  // (rt_placement_cells)
    if (f < 1.0f && traverse_keeps_game()) return scale;  // (Potato: only the scenery comes nearer)
    if (f > 1.0f) {
        static float cf = -1;
        if (cf < 0) {
            const char *e = getenv("SAVAGEWIND_CREATURE_SCALE");
            cf = e && atof(e) >= 1.0 && atof(e) <= 3.0 ? (float)atof(e) : CREATURE_FACTOR;
        }
        if (cf > f && traverse_class() == 2) f = cf;
    }
    static float env_max = -1, near_min = -1;
    if (env_max < 0) {
        const char *a = getenv("SAVAGEWIND_NEAR_MAX"), *b = getenv("SAVAGEWIND_NEAR_MIN");
        env_max = a && atof(a) >= 100 ? (float)atof(a) : NEAR_MAX;
        near_min = b ? (float)atof(b) : 0;
    }
    float near_max = trial() && trial()->near_max > 0 ? trial()->near_max : env_max;
    union { uint32_t u; float f; } s = {.u = scale}, d = {.u = dist};
    float game = (d.f > 0 ? d.f : 100.0f) * s.f;  // (the game's distance)
    if (game >= FAR_DIST) f = far_factor();
    else if (game < near_min) f = 1.0f;
    else if (f > 1.0f && game * f > near_max) f = game < near_max ? near_max / game : 1.0f;  // (never below the game's)
    s.f *= f;
    return s.u;
}

// A placement left out because the map's pool of placed objects was full (tools/patches.py _placement_pool_take, #1362:
// the Final Trial with Fixed high LOD crashed reading the missing entry). Logged the first times, with the setting
// that widens the range most.
void rt_placement_pool_full(void) {
    static _Atomic int n;
    int k = atomic_fetch_add(&n, 1);
    if (k < 3 || (k & (k + 1)) == 0)
        LOG("[draw distance] the map's placed object pool is full: a placement skipped (%d so far; draw distance factor "
            "%.2f)\n", k + 1, draw_distance_factor());
}

// The map's placement lists and the renderer of the placed models without an actor (tools/patches.py _placement_cap):
// a size the game makes them with -> PLACEMENT_ROOM times it. They are fixed arrays that the game fills each frame in
// map cell order and cuts without a word once full, so with more objects in range the ones left out were anywhere,
// near Link too (rt_placement_add counts them for the log). At 1.75x Lanayru Tower needs 4213 models (of the game's 3400: the rocks and the giant's ribs below it
// were missing), Akkala Tower 4273; at 1.15x the fullest of 42 places needed 3401.
// The further the setting reaches, the more room: twice up to 1.75x, three times up to 2.25x, then four (the sizes and
// their growth with the setting are itaskaev2's, #1407). Decided once, as the game's heap is made bigger for them when
// the program starts: a longer distance chosen while playing keeps them until the program starts again.
// (tests) SAVAGEWIND_PLACEMENT_ROOM=<1-4>: 1 is the game's own size.
static uint32_t placement_room(float f) { return f <= 1.75f ? PLACEMENT_ROOM : f <= 2.25f ? 3 : 4; }
static uint32_t g_room;
uint32_t rt_placement_cap(uint32_t game) {
    if (!g_room) {
        const char *e = getenv("SAVAGEWIND_PLACEMENT_ROOM");
        float f = draw_distance_factor(), far = far_factor();
        g_room = e && atoi(e) >= 1 && atoi(e) <= 4 ? (uint32_t)atoi(e) : placement_room(f > far ? f : far);
        LOG("[draw distance] room for placed objects: %u in range, %u as actors, %u drawn without one (%u times the "
            "game's), %u MB heap\n", 0x1000 * g_room, 0x5dc * g_room, 0xd48 * g_room, g_room, 20 * g_room);
    }
    return game * g_room;
}

// An object in range goes into one of the placement manager's eight lists (tools/patches.py _placement_list_add; count
// and room before it does). The log gets how full the first two ever were, and how many objects a list left out: the
// drawn one, 0, is also cut at the renderer's units. The lists of rt_placement_cells are counted apart.
void rt_placement_add(uint32_t list, uint32_t count, uint32_t room) {
    static struct { uint32_t n, room, out, told_n, told_out; } sets[2][8];
    if (list >= 8) return;
    const bool cell = t_cell;
    __typeof__(sets[0][0]) *l = sets[cell];
    if (!count && l[list].n) {  // (a new fill: the one before is whole)
        uint32_t n = l[list].n, out = l[list].out, units = 0xd48 * g_room;
        if (!cell && list == 0 && n > units && n - units > out) out = n - units;
        if (!cell && list < 2 && n > l[list].told_n + l[list].told_n / 10) {
            l[list].told_n = n;
            LOG("[draw distance] placed objects %s: %u, the most so far (room for %u)\n",
                list ? "as actors" : "in range", n, list ? l[list].room : units < l[0].room ? units : l[0].room);
        }
        if (out > l[list].told_out + l[list].told_out / 10) {
            l[list].told_out = out;
            LOG("[draw distance] FULL: placement list %u%s has room for %u and left out %u objects (draw distance "
                "factor %.2f)\n", list, cell ? " of a spawn cell" : "", l[list].room, out, draw_distance_factor());
        }
        l[list].n = l[list].out = 0;
    }
    l[list].room = room;
    l[list].n++;
    if ((int32_t)count >= (int32_t)room) l[list].out++;
}

// How fast an object that comes into range fades in (tools/patches.py _placement_unit; mass: the renderer of the placed
// models without an actor, buf: which of its three buffers it fills). The game adds 0.2 to its opacity 30 times a second:
// it is whole in 0.17 s, and bushes and rocks, which have no far model, popped in. About once a second the game looks for
// new ones, up to 400 at a time in a wood, so at Savage they take PLACEMENT_FADE. The renderer fades 512 at
// a time; near that (after a load or a warp) the game's own speed comes back, or the rest would wait for it.
// (tests) SAVAGEWIND_PLACEMENT_FADE=<seconds>: 0 is the game's.
#define FADE_BUSY 448u
void rt_placement_fade(uint64_t mass, uint32_t buf) {
    static float env = -1, game = 0.2f, set = -1;
    if (env < 0) {
        const char *e = getenv("SAVAGEWIND_PLACEMENT_FADE");
        env = e && atof(e) >= 0 && atof(e) <= 8 ? (float)atof(e) : PLACEMENT_FADE;
    }
    float *speed = (float *)(uintptr_t)(mass + 0x98);
    if (*speed != set) game = *speed;
    float s = trial() ? trial()->fade : level() == DRAWDIST_HIGH ? env : 0;
    uint32_t fading = buf < 3 ? LD32(mass + 0x120 + buf * 0x70) : FADE_BUSY;
    float want = s > 0 && fading < FADE_BUSY ? 1.0f / (30.0f * s) : game;
    if (want > game) want = game;
    if (*speed != want) *speed = want;
    set = want;
}

// What the game's heap grows by for them (runtime/kernel.c kernel_memory_setup). The game makes the renderer's heap with
// the smaller of its cap (20 MiB) and what its parent heap has free (39.4 MiB): at twice the cap alone it took all of it,
// and nothing was left for what the game makes there later. The 2 MiB are for the lists.
#define MASS_HEAP 0x1400000u
uint64_t rt_placement_heap_extra(void) {
    uint32_t more = rt_placement_cap(MASS_HEAP) - MASS_HEAP;
    return more ? more + 0x200000u : 0;
}

// The map's pool of placed objects (tools/patches.py _placement_pool_size): the entries the game makes it with -> the
// ones to make. A dungeon's pool has 4096: the Final Trial, which also places Hyrule's far models, uses 3553 at 1.15x
// and needs more at 1.5x, and what came after was skipped, the trial's own objects or not. Past POOL_FIELD the game
// takes the map for the overworld and makes 80600, plenty: left as they are.
#define POOL_FIELD 10000u
uint32_t rt_placement_pool_size(uint32_t game) {
    if (game > POOL_FIELD) return game;
    uint32_t n = rt_placement_cap(game);
    return n > POOL_FIELD ? POOL_FIELD : n;
}
