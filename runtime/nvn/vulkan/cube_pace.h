// The fade of the game's surroundings cube at the console's speed (exec.c env_cube_held, #1765).
//
// Water, wet ground and polished things reflect a 64x64 cube map of what is around the camera. The game draws one face
// of a new cube a frame, and mixes the last finished one into the cube the lighting reads with a constant blend of 0.2:
// faces 0 and 1 in one frame, 2 and 3 in the next, 4 and 5 in the one after, then again. The 0.2 has no time step: what
// comes into or out of the cube (an orange tower seen past a tree) fades over the same number of frames at any frame
// rate, 2.4 times faster than on the console at 72 fps, 4 times at 120.
//
// So above 30 fps only as many of those rounds are drawn as the game has at 30 fps, each whole and with the game's own
// 0.2. A smaller constant every round instead would lose its steps in the cube's 11-bit floats (6 bits of mantissa, 5
// for blue): at 120 fps the cube would stop short of its colours.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define CUBE_ROUND 3.0f  // frames a round takes
typedef struct {
    uint64_t addr, frame;  // the cube, the last frame that blended into it
    float owed;            // console frames since the last round drawn, less what that one was early
    bool held;             // the round in progress is left out
} CubePace;

// A blend into face layer, level of the cube at addr in this frame (counted up), ratio: the game's step in 30 fps
// frames (framepace_frame_ratio). Returns whether it is left out.
static inline bool cube_pace_held(CubePace *p, uint64_t addr, uint32_t layer, uint32_t level, uint64_t frame, float ratio) {
    // Another cube, or the first blend in a while: drawn at once
    if (p->addr != addr || frame < p->frame || frame - p->frame > 30) *p = (CubePace){.addr = addr, .frame = frame, .owed = CUBE_ROUND};
    p->owed += (float)(frame - p->frame) * ratio;
    p->frame = frame;
    if (layer || level) return p->held;
    // A round starts. At 30 fps or less every one is drawn, as on the console (the step varies a little around 1).
    if (ratio >= 0.95f) {
        p->held = false;
        p->owed = 0;
        return false;
    }
    p->held = p->owed < CUBE_ROUND - 0.5f;  // (the nearest round to when it is due, not the one after)
    if (!p->held) {
        p->owed -= CUBE_ROUND;
        if (p->owed > CUBE_ROUND) p->owed = CUBE_ROUND;  // (a long frame: not made up for)
    }
    return p->held;
}
