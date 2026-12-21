// Which copies of render targets back to guest memory the game's frame fence waits for with the GPU overlap
// (exec.c readback_schedule, renderer_wait_seq). Any other one arrives a frame later.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define READBACK_SEEN 128
// The draw that puts a colour of one of the game's water materials into a 1x1 target (the only one with this shader). The
// game goes through all of them, reading each back before it draws the next into the same two targets: 57 and 88 reads.
#define READBACK_WATER_FS UINT64_C(0xeb252fe1216ca680)
typedef struct { uint64_t addr, frame, n; } ReadbackSeen;  // a target: its last readback's frame, how many since a load

// A readback of `texels` pixels at addr, in this frame, drawn with the fragment shader fs. loading: the loading screen is
// up. first (SAVAGEWIND_VK_WAIT_TINY_READBACKS): above 0, that many reads of a tiny target after a load are waited for
// too; below 0, all of them.
static inline bool readback_wait(ReadbackSeen seen[READBACK_SEEN], uint64_t addr, uint64_t frame, uint32_t texels,
                                 uint64_t fs, bool loading, int first) {
    if (loading)
        for (int i = 0; i < READBACK_SEEN; i++) seen[i].n = 0;
    int k = 0;  // (its entry, or the one unused for longest: with one entry shared by the rest, each looked new every time)
    for (int i = 0; i < READBACK_SEEN; i++) {
        if (seen[i].addr == addr) { k = i; break; }
        if (seen[i].frame < seen[k].frame || (!seen[i].addr && seen[k].addr)) k = i;
    }
    ReadbackSeen *s = &seen[k];
    bool streaming = s->addr == addr && s->frame + 16 >= frame;
    if (s->addr != addr) s->n = 0;
    s->addr = addr;
    s->frame = frame;
    s->n++;
    // Not read back within the last 16 frames (a photo, a map tile): the game reads this frame's pixels
    if (!streaming) return true;
    if (fs == READBACK_WATER_FS) return true;
    return texels <= 16 && (loading || first < 0 || s->n <= (uint64_t)first);
}
