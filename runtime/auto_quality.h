// Automatic quality (Video > Automatic (benchmark)): which level a PC gets, as functions of numbers only, no game and no
// settings (tests/test_auto_quality.c). The levels are presets that exist; what applies them is elsewhere.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { AQ_POTATO, AQ_ORIGINAL_DYNAMIC, AQ_ORIGINAL, AQ_HIGH, AQ_SAVAGE, AQ_LEVELS };
#define AQ_TARGET 60.0f  // the aim, for everybody (a lower frame rate limit or screen lowers it)

typedef struct { bool discrete; uint32_t vram_mb, ram_mb, height; } AqPc;  // (vram: the card's own, or what an integrated one may take)

// Before the first frame: careful on purpose.
static inline int aq_first(const AqPc *pc) {
    if (pc->ram_mb < 12000 || (!pc->discrete && pc->vram_mb < 4000)) return AQ_POTATO;
    if (!pc->discrete || pc->vram_mb < 5900 || pc->height > 1440) return AQ_ORIGINAL_DYNAMIC;
    return AQ_ORIGINAL;
}

// What one window of play in the open world measured. cpu_ms: the processor time a frame of the game's busiest thread
// (kernel.c kernel_frame_split; 0: not known). It is nearly the same with a frame rate limit and without (4.6 and 4.4 ms, 5.3 and
// 4.9 on Original, 5.7 and 5.7 on Savage), and the frames without one took 1.40 to 1.65 times as long. gpu_ms reads high under a limit: the
// card lowers its clock (6.4 ms at 60 fps, 4.5 without a limit), so it never promises room that isn't there.
// scale: Dynamic's picture size, 1 = whole.
typedef struct { float fps, gpu_ms, cpu_ms, scale; } AqWindow;
#define AQ_FRAME_OF_CPU 1.65f

// The button measures the levels themselves, one after the other, with no frame rate limit: no cost table, and the
// processor and the graphics card are both in the number. fps: what each level gave at this place (0: not measured yet).
// home: the level the player had; from: where this place starts (home, or what the place before chose); top: the
// highest to try; skip: levels that would change nothing against the next one up (a bit each). Going above home asks
// for room, as no two places cost the same; staying asks only for nearly the target.
typedef struct { int level; bool measure; const char *why; } AqNext;  // (measure: that level next; or else it is chosen)
#define AQ_ROOM 1.25f
static inline AqNext aq_next(const float fps[AQ_LEVELS], int from, int home, int top, uint32_t skip, float target) {
    if (!(target > 0 && target < AQ_TARGET)) target = AQ_TARGET;
#define HOLDS(i) (fps[i] >= target * ((i) > home ? AQ_ROOM : 0.9f))
    if (!(fps[from] > 0)) return (AqNext){from, true, "measured first"};
    if (HOLDS(from)) {
        for (int at = from;;) {
            int up = at + 1;
            while (up <= top && (skip >> up & 1)) up++;
            if (up > top) return (AqNext){at, false, "the highest there is to try"};
            if (fps[at] < target * AQ_ROOM) return (AqNext){at, false, "it holds the aim, without room for more"};
            if (!(fps[up] > 0)) return (AqNext){up, true, "room to spare"};
            if (!HOLDS(up)) return (AqNext){at, false, "the next level is too slow"};
            at = up;
        }
    }
    float best = fps[from];
    for (int i = from - 1; i >= 0; i--) {
        if (skip >> i & 1) continue;
        if (!(fps[i] > 0)) return (AqNext){i, true, "short of the aim"};
        if (HOLDS(i)) return (AqNext){i, false, "the highest that holds the aim"};
        if (fps[i] > best) best = fps[i];
    }
    // (none holds it: the processor is the limit, or the PC is slow for the game. The highest that is as fast as any)
    int i = from < home ? from : home;
    while (i > 0 && !(fps[i] >= best * 0.95f)) i--;
    return (AqNext){i, false, "none holds the aim: the best of the fastest"};
#undef HOLDS
}

typedef enum { AQ_STAY, AQ_DOWN, AQ_DOWN_CPU, AQ_UP } AqMove;  // (AQ_DOWN_CPU: draw distance and shadows a step down, the level stays)
typedef struct { AqMove move; int level; const char *why; } AqChoice;

// A level's cost against Original's, GPU and CPU (RTX 3060, 1920x1200, Kakariko, 2026-12-27: GPU 1.3 on High, 1.8 on
// Savage; the frame without a limit 1.03 and 1.4; GPU on the Plateau 1.4 and 1.7. Rounded up: one PC, a first value)
static const float aq_cost_gpu[AQ_LEVELS] = {0.8f, 1.0f, 1.0f, 1.4f, 2.1f};
static const float aq_cost_cpu[AQ_LEVELS] = {1.0f, 1.0f, 1.0f, 1.15f, 1.5f};

// n windows, a minute or more apart; the slowest of each figure decides. top: the highest level allowed (High for the
// one correction while playing, Savage for the button). full: a texture pack, or the video memory nearly full: never up.
static inline AqChoice aq_correct(int level, const AqWindow *w, int n, float target, int top, bool full) {
    AqChoice c = {AQ_STAY, level, "nothing measured"};
    if (n <= 0 || level < 0 || level >= AQ_LEVELS) return c;
    if (!(target > 0 && target < AQ_TARGET)) target = AQ_TARGET;
    float fps = w[0].fps, at = w[0].gpu_ms, gpu = 0, busy = 0, scale = 1;  // (at: the graphics card's time in the slowest window)
    bool known = true;
    for (int i = 0; i < n; i++) {
        if (!(w[i].fps > 0) || !(w[i].gpu_ms > 0)) return c;
        if (w[i].fps < fps) fps = w[i].fps, at = w[i].gpu_ms;
        if (w[i].gpu_ms > gpu) gpu = w[i].gpu_ms;
        if (w[i].cpu_ms * AQ_FRAME_OF_CPU > busy) busy = w[i].cpu_ms * AQ_FRAME_OF_CPU;
        if (!(w[i].cpu_ms > 0)) known = false;
        if (w[i].scale < scale) scale = w[i].scale;
    }
    const float frame = 1000.0f / target;
    if (fps < target * 0.9f) {
        if (at < 0.85f * 1000.0f / fps) return (AqChoice){AQ_DOWN_CPU, level, "short of the aim, the processor is the limit"};
        if (level == AQ_POTATO) return (AqChoice){AQ_STAY, level, "short of the aim, nothing lighter"};
        return (AqChoice){AQ_DOWN, level - 1, "short of the aim, the graphics card is the limit"};
    }
    if (full) return (AqChoice){AQ_STAY, level, "the video memory is nearly full"};
    if (level >= top) return (AqChoice){AQ_STAY, level, "as high as it goes by itself"};
    if (scale < 0.99f) return (AqChoice){AQ_STAY, level, "Dynamic already draws fewer pixels"};
    if (gpu >= frame * 0.5f) return (AqChoice){AQ_STAY, level, "it fits"};
    const int up = level + 1;
    if (gpu * aq_cost_gpu[up] / aq_cost_gpu[level] >= frame * 0.8f) return (AqChoice){AQ_STAY, level, "the next level wouldn't fit the graphics card"};
    if (!known) return (AqChoice){AQ_STAY, level, "the processor's time isn't known"};
    if (busy * aq_cost_cpu[up] / aq_cost_cpu[level] >= frame * 0.8f) return (AqChoice){AQ_STAY, level, "the next level wouldn't fit the processor"};
    return (AqChoice){AQ_UP, up, "room to spare"};
}
