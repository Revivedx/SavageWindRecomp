// The Dynamic mode's decision (Video > Upscaler quality > Dynamic): how much smaller the scene is drawn, from the frame
// rate only, no game and no renderer (tests/test_dynamic_res.c). output_scale.c dynamic_res_tick feeds it, in play only.
#pragma once
#include <stdbool.h>

#define DYN_RES_STEPS 8        // 1.0 (Native) down to 3.0x, the upscaler's scale factors
#define DYN_RES_HOLD 60        // frames a step is held before its rate is judged (1 s at 60 fps) ...
#define DYN_RES_WINDOW 1.1f    // ... and at least this many seconds: the rate is the last second's (perfmon.c)
#define DYN_RES_SHRINK 0.92f   // under this share of the target, try one step smaller
#define DYN_RES_GROW 1.10f     // over it, one step sharper
#define DYN_RES_GAIN 1.05f     // a step smaller has to gain at least this share of the rate to be kept
#define DYN_RES_AGE 300.0f     // seconds of play after which a floor may be looked for again, behind a loading screen ...
#define DYN_RES_AGE_ON_FOOT 450.0f  // ... and without one, at full size
#define DYN_RES_ASK 25.0f      // seconds at a floor until the size before it is measured again, twice as long after each yes ...
#define DYN_RES_ASK_MAX 450.0f // ... up to this
#define DYN_RES_STILL 1.02f    // what the smaller size has to gain then to be kept
#define DYN_RES_WAIT 5.0f      // a size that was too slow isn't tried again for this many seconds, twice as many each time ...
#define DYN_RES_WAIT_MAX 40.0f // ... up to this
#define DYN_RES_SAID 5.0f      // seconds at the size it went back to before its verdict is worth a line in the log ...
#define DYN_RES_SETTLED 20.0f  // ... and at a size that holds the target
#define DYN_RES_FULL 0.97f     // over this share of the target the log calls a rate the target (a limit of 60 measures 59.4)
#define DYN_RES_HELD 10.0f     // held for this long, a size counts as fast enough: its next wait starts over
static const double k_dyn_res_factors[DYN_RES_STEPS] = {1.0, 1.3, 1.5, 1.7, 2.0, 2.4, 2.7, 3.0};

typedef struct {
    volatile int step;          // 0: Native (other threads read it)
    int hold;                   // frames since the last decision
    int probe;                  // the step whose gain is being measured (-1: none) ...
    int from;                   // ... over this one
    int doubt;                  // a step that showed no gain once (-1: none): a second time decides
    int back;                   // the step just left, to measure the one before it once more (-1: none) ...
    float was;                  // ... and the rate that one had before
    int up;                     // the floor left for the size before it, to see that it still gains (-1: none) ...
    float ask;                  // ... in how many seconds that is asked again ...
    float asked;                // ... and the last wait for it
    float age;                  // seconds of play since the floor was found
    int floor;                  // the last step that gained frames: never smaller (-1: not found yet, 0: the CPU is the limit)
    float rate[DYN_RES_STEPS];  // the settled rate measured at each step
    int at;                     // the step ...
    float held;                 // ... held for this many seconds
    float wait[DYN_RES_STEPS];  // the last wait given to a step that was too slow (0: none) ...
    float left[DYN_RES_STEPS];  // ... what is left of it ...
    float gain[DYN_RES_STEPS];  // ... and how much faster the step smaller was
} DynRes;
#define DYN_RES_START {.probe = -1, .doubt = -1, .back = -1, .up = -1, .floor = -1}

// Out of play (title, loading, cutscene): a step being measured is taken back, to be judged later.
static inline void dyn_res_interrupt(DynRes *d) {
    d->hold = 0;
    if (d->probe >= 0) d->step = d->from;
    if (d->up >= 0) d->step = d->up;
    d->probe = d->back = d->up = -1;
}

// Behind a loading screen. What the limit was in one place says little of the next: a village keeps the processor busy, the
// field outside the card. So a floor found minutes ago is forgotten and the search starts over at full size (from the
// step it had, every search would be one more chance for noise to pass for a gain, and the picture would only get softer).
static inline void dyn_res_new_place(DynRes *d) {
    for (int i = 0; i < DYN_RES_STEPS; i++) d->wait[i] = d->left[i] = 0;
    if (d->up >= 0) d->step = d->up;
    d->back = d->up = -1;
    if (d->floor >= 0 && d->age >= DYN_RES_AGE) *d = (DynRes)DYN_RES_START;
}

// A size too slow for the target was left for a smaller one that gained: at the target there the sharper one would be
// tried again at once, and in a steady place the picture went 1.5x, 1.7x, 1.5x... for ever (8K, every 1 to 3 s, a long
// frame each time). So it waits, longer each time it fails; not for good, or one heavy place would keep the picture soft.
static inline void dyn_res_too_slow(DynRes *d, int step) {
    float w = d->wait[step] * 2;
    d->wait[step] = d->left[step] = w < DYN_RES_WAIT ? DYN_RES_WAIT : w > DYN_RES_WAIT_MAX ? DYN_RES_WAIT_MAX : w;
    d->gain[step] = d->rate[step + 1] / d->rate[step];
}

// Whether the size before may be tried now: its wait is over, or the rate here says it would hold the target.
static inline bool dyn_res_may_sharpen(const DynRes *d, float rate, double target) {
    return d->step > 0 && (d->left[d->step - 1] <= 0 || rate >= target * d->gain[d->step - 1]);
}

// For the log: why it stays at this size, once it has (NULL: still looking). The same pointer for the same reason.
static inline const char *dyn_res_verdict(const DynRes *d, float presented, double target, int max_step) {
    if (d->probe >= 0 || d->at != d->step) return 0;
    // (up to the target itself, not only to where a smaller size is tried: at 221 fps of 240 the reason went back and forth)
    if (presented < target * DYN_RES_FULL && d->floor == d->step && d->held >= DYN_RES_SAID)
        return d->floor == 0 ? "a smaller size gained no frames, the processor is the limit" : "a smaller size gained no more frames";
    if (d->held < DYN_RES_SETTLED) return 0;
    if (presented >= target * DYN_RES_SHRINK) return "fast enough";
    return d->step >= max_step ? "the smallest size allowed" : "the upscaler doesn't allow a smaller size here";
}

// What a size this many steps smaller has to gain
static inline float dyn_res_gain(int steps) { return steps > 1 ? DYN_RES_GAIN * DYN_RES_GAIN : DYN_RES_GAIN; }

// Once per frame. fps: the last second's rate of the game's own frames; presented: with the generated ones, the rate to
// hold. ok (or NULL): whether the picture may change size by this ratio. Returns what was decided, NULL: nothing.
static inline const char *dyn_res_frame(DynRes *d, float fps, float presented, double target, int max_step, bool (*ok)(double ratio)) {
    if (d->at != d->step) d->at = d->step, d->held = 0;
    if (d->ask > 0) d->ask -= 1 / fps;
    d->age += 1 / fps, d->held += 1 / fps;
    for (int i = 0; i < DYN_RES_STEPS; i++) {
        if (d->left[i] > 0) d->left[i] -= 1 / fps;
        if (i >= d->step && d->held >= DYN_RES_HELD) d->wait[i] = 0;
    }
    // (at 120 fps 60 frames are half a second: half of the rate read then was still the step before's)
    float need = fps * DYN_RES_WINDOW;
    if (++d->hold < DYN_RES_HOLD || d->hold < need) return 0;
    d->hold = 0;
    // (at full size for the processor's sake, and no loading screen since: on foot from a village into the field it stayed
    // there for good. Later than behind a loading screen, a better moment, and not from a smaller size: a second of the
    // full one in the middle of play would show)
    if (d->floor == 0 && d->age >= DYN_RES_AGE_ON_FOOT) d->floor = d->doubt = -1;
#define FITS(s) (!ok || ok(k_dyn_res_factors[d->step] / k_dyn_res_factors[s]))
    float ratio = (float)(presented / target);
    d->rate[d->step] = presented;
    if (d->step > max_step) {  // (Render scale lowered since: back to the smallest size it allows)
        d->step = max_step;
        d->probe = d->back = d->up = -1;
        return "render scale: the smallest allowed";
    }
    const char *did = 0;
    if (d->up >= 0) {
        // (the size before the floor was taken a hold ago. In a village with uneven frames a gain that was only noise left
        // the picture softer until the next loading screen, for nothing: the processor was the limit. So the floor has to
        // show its gain again, measured on both sides. One size at a time: full size would be a long dip for a card at its
        // limit. No gain: the size before it is asked the same at once, up to full size.)
        const int small = d->up;
        if (ratio >= DYN_RES_SHRINK) d->up = -1;  // (fast enough now)
        else if (d->step < small) {
            d->step = small;
            return "back, to measure the smaller size once more";
        } else {
            d->up = -1;
            if ((d->was + presented) / 2 < d->rate[small - 1] * DYN_RES_STILL) {
                d->step = d->floor = small - 1, d->age = d->ask = 0;
                return "the smaller size gains nothing: sharper";
            }
            d->ask = d->asked = d->asked * 2 > DYN_RES_ASK_MAX ? DYN_RES_ASK_MAX : d->asked * 2;
            return "the smaller size still gains";
        }
    }
    if (d->probe >= 0) {
        // (a step smaller was taken a hold ago. Keep it only if it gained frames over the step it came from: that is
        // the whole test of whether the GPU is the limit here.)
        int probe = d->probe;
        d->probe = -1;
        // On the move the place itself gets heavier or lighter by more than a step gains between one look and the next: a
        // card at its limit stayed at 1.0x to 1.5x, 36 to 47 fps, where 2.4x gave 61, another size each run (#589). So no
        // gain is only believed once the step before has been measured on both sides of it. Nor is the first step's gain:
        // a processor at its limit would get a softer picture for nothing. But once the target is held there is nothing to
        // ask (the sharper size is tried again from there anyway), nor for a full size found too slow a moment ago: at a
        // target of 60 each new try of it made two dips to 43 fps instead of one.
        const int from = d->from;
        const bool sure = ratio >= DYN_RES_SHRINK || d->wait[from] > 0;
        if (d->rate[probe] < d->rate[from] * dyn_res_gain(probe - from) || ((!from || probe - from > 1) && !sure)) {
            d->step = from;
            d->back = probe, d->was = d->rate[from];
            return "back, to measure the size before once more";
        }
        d->doubt = -1;
        for (int i = from; i < probe; i++) dyn_res_too_slow(d, i);
        did = "kept: it gained frames";  // (still short of the target: the next step at once, this rate is its measure)
        if (ratio >= DYN_RES_SHRINK) return did;
    } else if (d->back >= 0) {
        int probe = d->back;
        d->back = -1;
        if (ratio >= DYN_RES_SHRINK) return 0;  // (fast enough now)
        if (d->rate[probe] >= (d->was + presented) / 2 * dyn_res_gain(probe - d->step)) {
            d->doubt = -1;
            for (int i = d->step; i < probe; i++) dyn_res_too_slow(d, i);
            d->step = probe;
            return "it gained frames: smaller again";
        }
        // (a stretch of slow frames hides a gain: at 8K, 41 fps and 46 a step smaller, frames of 40 to 79 ms for
        // over two seconds made it read 40, and the run stayed at 41 instead of 54. So a "no" counts only the second
        // time, after a new look at the step before; looking twice in a row would stay inside the same stretch.)
        // One size can gain next to nothing and the one after it a lot (8K on an RTX 3060: 121 fps at 2.0x, 126 at 2.4x,
        // 140 at 2.7x, 153 at 3.0x), so before it stays for good, the size after that one is measured too, the same way.
        // Not from full size: with the processor at its limit each try is a softer second for nothing.
        if (d->doubt == probe && d->step > 0 && probe < max_step && FITS(probe + 1)) {
            d->from = d->step, d->probe = d->step = probe + 1;
            return "no gain: trying the size after it";
        }
        if (d->doubt == probe || probe - d->step > 1) {
            // (no gain: the step before is where the GPU stopped being the limit. Back to it and never smaller -
            // all the way back to Native threw away the steps that had gained: 1440p at 200%, 53 fps at 1.0x, 75 at
            // 1.3x, 73 at 1.5x, and it went back to 53. Only when the first step gains nothing is it the CPU.)
            d->doubt = -1;
            d->floor = d->step, d->age = 0, d->ask = d->asked = DYN_RES_ASK;
            return d->floor == 0 ? "no gain: CPU-bound, Native" : "no gain smaller: this size, the smallest from now on";
        }
        d->doubt = probe;
    }
    if (ratio > DYN_RES_GROW && dyn_res_may_sharpen(d, presented, target) && FITS(d->step - 1)) {
        d->step--;
        return "headroom";
    }
    if (ratio >= DYN_RES_SHRINK && dyn_res_may_sharpen(d, presented, target) && FITS(d->step - 1)) {
        // (at the target, or close enough that a smaller step is not called for: drift back towards full resolution
        // one step at a time. The start-up transients may have taken a few steps down; this walks them back once the
        // scene has settled, without a gain test that would need another step to compare against.)
        d->step--;
        return "at target: sharper";
    }
    // (nor is there a verdict where the upscaler doesn't allow the size after it: FSR 4, two sizes. A gain that was only
    // noise kept the picture softer there for good)
    const bool stays = ratio < DYN_RES_SHRINK && d->step > 0 && (d->floor == d->step || d->step == max_step || !FITS(d->step + 1));
    if (stays && !d->asked) d->ask = d->asked = DYN_RES_ASK;  // (the smallest size, reached with a gain at every step)
    if (stays && d->ask <= 0 && FITS(d->step - 1)) {
        d->was = presented, d->up = d->step--;
        return "the size before once more: does the smaller one still gain?";
    }
    if (ratio < DYN_RES_SHRINK && d->step < max_step && (d->floor < 0 || d->step < d->floor) && FITS(d->step + 1)) {
        d->from = d->step, d->probe = ++d->step;  // (well under the target: try one step smaller, judge it next time)
        return did ? "kept: it gained frames, trying smaller" : "trying smaller";
    }
#undef FITS
    return did;
}
