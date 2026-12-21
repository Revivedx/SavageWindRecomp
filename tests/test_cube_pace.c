// cube_pace.h: the surroundings cube fades as fast as on the console at any frame rate (#1765)
#include "../runtime/nvn/vulkan/cube_pace.h"
#include <stdio.h>
#include <stdlib.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); fails++; } } while (0)

// `seconds` at fps, as the game blends: two faces of four levels a frame. Returns the rounds drawn; a round must be drawn
// whole or not at all, and *gap is the longest time between two drawn, in console frames.
static int rounds(CubePace *p, uint64_t *frame, double fps, double seconds, double jitter, double *gap) {
    int drawn = 0, n = (int)(seconds * fps / 3);
    double since = 0;
    if (gap) *gap = 0;
    for (int r = 0; r < n; r++) {
        int held = 0;
        for (uint32_t f = 0; f < 3; f++, ++*frame) {
            float ratio = (float)(30 / fps * (1 + jitter * ((*frame * 7 % 11) / 5.0 - 1)));
            for (uint32_t level = 0; level < 4; level++)
                for (uint32_t k = 0; k < 2; k++) held += cube_pace_held(p, 0x1000, f * 2 + k, level, *frame, ratio);
        }
        CHECK(held == 0 || held == 24);
        since += 3 * 30 / fps;
        if (!held) {
            if (gap && since > *gap && drawn) *gap = since;
            since = 0, drawn++;
        }
    }
    return drawn;
}

int main(void) {
    static const double fps[] = {20, 24, 30, 36, 40, 45, 50, 60, 72, 90, 100, 120, 144, 165, 240};
    for (unsigned i = 0; i < sizeof fps / sizeof *fps; i++) {
        CubePace p = {0};
        uint64_t frame = 1000;
        double gap;
        int n = rounds(&p, &frame, fps[i], 60, 0.02, &gap);
        int want = fps[i] <= 30 ? (int)(60 * fps[i] / 3) : 600;  // (ten a second; below 30 fps every one there is)
        if (abs(n - want) > want / 50 + 1 || gap > 6.01) printf("%g fps: %d rounds a minute, %d wanted, longest wait %.2f console frames\n", fps[i], n, want, gap);
        CHECK(abs(n - want) <= want / 50 + 1);
        CHECK(gap <= 6.01);
    }
    CubePace p = {0};
    uint64_t frame = 1;
    CHECK(!cube_pace_held(&p, 0x1000, 0, 0, frame, 0.25f));  // the first one is drawn
    rounds(&p, &frame, 120, 1, 0, NULL);
    CHECK(!cube_pace_held(&p, 0x2000, 0, 0, frame, 0.25f));  // and the first into another cube
    CHECK(!cube_pace_held(&p, 0x1000, 0, 0, frame, 0.25f));
    rounds(&p, &frame, 120, 1, 0, NULL);
    frame += 100;  // (a menu, a load)
    CHECK(!cube_pace_held(&p, 0x1000, 0, 0, frame, 0.25f));
    // A round left out halfway through a frame rate change stays left out: never half a cube
    rounds(&p, &frame, 120, 1, 0, NULL);
    while (!cube_pace_held(&p, 0x1000, 0, 0, frame, 0.25f)) frame += 3;
    CHECK(cube_pace_held(&p, 0x1000, 2, 0, frame + 1, 1) && cube_pace_held(&p, 0x1000, 5, 3, frame + 2, 1));
    CHECK(!cube_pace_held(&p, 0x1000, 0, 0, frame + 3, 1));
    if (!fails) printf("surroundings cube pace: ok\n");
    return fails != 0;
}
