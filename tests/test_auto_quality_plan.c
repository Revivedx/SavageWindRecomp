// runtime/auto_quality_plan.h: what a change of level changes, what it leaves to the player, and undo. make test-auto-quality-plan
#include "auto_quality_plan.h"
#include <stdio.h>
#include <string.h>

enum { OFF, FSR1 = 2, DLSS = 5, QUALITY = 1, DYNAMIC = 6 };
enum { ORIGINAL_DYNAMIC, ORIGINAL, HIGH, LEVELS };
//                                 draw shad bloom dof grass flare aniso aa fxaa upscaler mode scale sharp ao shafts lamps tone
static const AqSet L[LEVELS] = {{{0, 0, 100, 1, 1, 1, 1, 0, 1, FSR1, DYNAMIC, 2, 0, 1, 1, 1, 1}},
                                {{0, 0, 100, 1, 1, 1, 1, 0, 1, OFF, QUALITY, 2, 0, 1, 1, 1, 1}},
                                {{1, 1, 100, 1, 1, 1, 3, 2, 0, OFF, QUALITY, 3, 0, 1, 1, 1, 1}}};
static int failed;
static AqSet with(AqSet s, int f, int v) { s.v[f] = v; return s; }
static void plan(const char *what, AqSet now, int to, uint32_t marked, uint32_t locked, bool all, int change, int kept) {
    int from = aq_nearest(&now, L, LEVELS, locked);
    AqPlan p = aq_plan(&now, &L[from], &L[to], marked, locked, all);
    int c = __builtin_popcount(p.change), k = __builtin_popcount(p.kept);
    bool ok = c == change && k == kept;
    printf("%-62s from %d: %d changed, %d left%s\n", what, from, c, k, ok ? "" : "   <-- WRONG");
    failed += !ok;
}
static unsigned seed = 1;
static unsigned rnd(unsigned n) { seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5; return seed % n; }

int main(void) {
    const uint32_t shadows = AQF_BIT(AQF_SHADOWS);
    plan("Original to High", L[ORIGINAL], HIGH, 0, 0, false, 6, 0);
    plan("the same level", L[HIGH], HIGH, 0, 0, false, 0, 0);
    plan("shadows of their own", with(L[ORIGINAL], AQF_SHADOWS, 3), HIGH, 0, 0, false, 5, 1);
    plan("... change them too", with(L[ORIGINAL], AQF_SHADOWS, 3), HIGH, 0, 0, true, 6, 0);
    plan("shadows set by hand to what the level had", L[ORIGINAL], HIGH, shadows, 0, false, 5, 1);
    plan("grass off by hand: neither level says anything about it", with(L[ORIGINAL], AQF_GRASS, 0), HIGH, 0, 0, false, 6, 0);
    plan("... not even with change them too", with(L[ORIGINAL], AQF_GRASS, 0), HIGH, 0, 0, true, 6, 0);
    plan("Original to Original + Dynamic", L[ORIGINAL], ORIGINAL_DYNAMIC, 0, 0, false, 2, 0);
    plan("... with the mode already on Dynamic, no upscaler", with(L[ORIGINAL], AQF_UPSCALE_QUALITY, DYNAMIC), ORIGINAL_DYNAMIC, 0, 0, false, 1, 0);
    plan("... and back", L[ORIGINAL_DYNAMIC], ORIGINAL, 0, 0, false, 1, 0);
    plan("DLSS stays, with its mode and render scale", with(L[ORIGINAL], AQF_UPSCALER, DLSS), HIGH, 0, AQF_UPSCALING, false, 5, 0);
    plan("... also with change them too", with(L[ORIGINAL], AQF_UPSCALER, DLSS), ORIGINAL_DYNAMIC, 0, AQF_UPSCALING, true, 0, 0);
    AqSet own = with(with(L[HIGH], AQF_UPSCALER, FSR1), AQF_UPSCALE_QUALITY, QUALITY);
    plan("FSR 1 on Quality of their own, High to Original + Dynamic", own, ORIGINAL_DYNAMIC, 0, 0, false, 6, 1);

    // undo: all back, but for what the player set since
    AqSet now = L[ORIGINAL];
    AqUndo u = aq_apply(&now, &L[HIGH], aq_plan(&now, &L[ORIGINAL], &L[HIGH], 0, 0, false).change);
    now.v[AQF_SHADOWS] = 3;
    aq_undo(&now, &u);
    AqSet want = with(L[ORIGINAL], AQF_SHADOWS, 3);
    if (memcmp(&now, &want, sizeof now)) puts("undo   <-- WRONG"), failed++;
    if (aq_undo(&now, &u)) puts("a second undo did something   <-- WRONG"), failed++;

    // any settings, any marks: what is the player's or locked never changes unless asked, and undo gives everything back
    for (int i = 0; i < 200000; i++) {
        AqSet s = L[rnd(LEVELS)];
        for (int n = rnd(5); n > 0; n--) s.v[rnd(AQF_COUNT)] = rnd(4);
        uint32_t marked = rnd(3) ? 0 : rnd(1u << AQF_COUNT), locked = rnd(2) ? AQF_UPSCALING : 0;
        bool all = rnd(2);
        int from = aq_nearest(&s, L, LEVELS, locked), to = rnd(LEVELS);
        AqPlan p = aq_plan(&s, &L[from], &L[to], marked, locked, all);
        uint32_t theirs = marked | aq_differ(&s, &L[from]);
        AqSet t = s;
        AqUndo b = aq_apply(&t, &L[to], p.change);
        if ((p.change | p.kept) & locked || p.change & p.kept || (all && p.kept) || (!all && p.change & theirs)) { printf("rule broken at %d\n", i); return 1; }
        if (!theirs && !locked && aq_differ(&t, &L[to])) { printf("not the level at %d\n", i); return 1; }
        aq_undo(&t, &b);
        if (memcmp(&t, &s, sizeof t)) { printf("undo at %d\n", i); return 1; }
    }
    printf(failed ? "auto quality plan: %d wrong\n" : "auto quality plan: ok\n", failed);
    return failed != 0;
}
