// Per-object motion vectors (mvec.c): the scene draws of each frame, matched to the same draws of the previous
// frame, with copies of the inputs their vertex shaders read (the game's constant buffers, the instanced streams),
// kept for the frame after. See docs/motion-vectors-spike.md for why it works this way.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "vk.h"

#define MVEC_CB 14    // the game's constant buffers, hardware slots 3..16
#define MVEC_INST 4   // instanced streams copied per draw
#define MVEC_FEAT 48  // a draw's fingerprint: the first 12 floats of each of its first 4 constant buffers
// A motion program's inputs (maxwell/translate.c, ShaderKey mvec): the previous frame's history buffer at this binding
// of the vertex set, and push constants: uint mflag (1: the draw moved, its vertex shader also runs on the previous
// frame's inputs; 0: it stood still or has no match, the camera's motion is its vector), uint pb[14] (where each
// constant buffer slot 3..16 starts, in 16-byte units) then uint pbn[14] (its size, in 16-byte units)
#define MVEC_HISTORY_BINDING 63
#define MVEC_PUSH 116

// A scene draw as draw_ sees it (exec.c): what identifies it and where its vertex shader's inputs are in guest memory.
// Packed: the translating thread writes one for every scene draw and the motion vector thread reads it, so every cache
// line of it crosses from one core to the other (a draw is 2 lines in the ring, mvec.c; at 900 bytes a draw with the
// two threads' counters in one line it cost the translating thread ~0.2 us a draw, 0.5 ms a frame).
typedef struct { uint64_t addr; uint32_t size; uint8_t slot, pad[3]; } MvecCb;                // a constant buffer the vertex shader reads
typedef struct { uint64_t addr, size; uint32_t stride, divisor, index, pad; } MvecInst;      // an instanced stream it reads
typedef struct {
    uint8_t kind;    // (mvec.c: 0 a draw, 1 a new frame: inst, base_inst = its slot and the previous frame's)
    uint8_t ncb, ninst, flags;  // flags: MVEC_DRAWN_TEXTURE
    int32_t base_vertex;
    uint64_t gen;    // guest copy generation (exec.c gcopy_gen): equal ranges of one generation hold equal bytes
    uint64_t pkey;   // mvec_mix(vertex shader code address, fragment shader code address)
    uint64_t skey;   // the non-instanced streams the vertex shader reads: their addresses, mvec_mix'ed in stream order
    uint64_t iaddr;  // index buffer (0: not indexed)
    const void *vi;  // the vertex shader's ShaderInfo: the vec4s it reads of each buffer (cbuf_rows)
    uint32_t count, first, inst, base_inst;
} MvecHead;
// The vertex shader samples a texture the GPU draws into (exec.c draw_): what it read in the previous frame is gone
enum { MVEC_DRAWN_TEXTURE = 1 };
typedef struct { MvecHead h; MvecCb cb[16]; MvecInst in[MVEC_INST]; } MvecDrawIn;  // (cb: MVEC_CB used)
_Static_assert(sizeof(MvecHead) == 64 && sizeof(MvecCb) == 16 && sizeof(MvecInst) == 32, "mvec ring cells");
static inline uint64_t mvec_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

// One recorded draw: its identity, its match in the previous frame and its copied inputs (offsets in its frame's
// history buffer, mvec_records)
typedef struct {
    uint64_t key;
    uint64_t key2;  // the key without the index buffer and range (mvec.c prev_match_loose)
    uint32_t ord;   // among this frame's draws with the same key, in draw order
    int32_t prev;   // the matching record of the previous frame, -1: none
    float dist;     // its fingerprint's distance from that record's (mvec.c fingerprint_distance)
    float jump;     // the largest change of a fingerprint value since that record (mvec_match.h; 0: none)
    uint8_t nfeat;
    float feat[MVEC_FEAT];  // the fingerprint: what tells apart draws of one key (the object's own constants)
    uint8_t ncb, ninst;
    uint8_t cb_slot[MVEC_CB];
    uint32_t cb_off[MVEC_CB], cb_size[MVEC_CB];
    uint8_t inst_stream[MVEC_INST];
    uint32_t inst_off[MVEC_INST], inst_size[MVEC_INST];
    uint64_t hash;  // of its inputs: the constants its vertex shader reads (but the camera block's matrices) and instanced streams
} MvecRec;

bool mvec_enabled(void);  // Video > Anti-aliasing TAA, or SAVAGEWIND_MVEC=1
bool mvec_for_framegen(void);  // frame generation takes them: SAVAGEWIND_FG_OBJECT_VECTORS=1 (default: the camera's)
// A scene draw of the current frame, recorded in two steps by the thread that translates the game's command lists:
// mvec_draw_begin gives the place to describe it in (NULL: off), mvec_draw_commit hands it on and returns its number.
// The work itself - copying the vertex shader's inputs into the history, matching the draw with one of the previous
// frame, telling whether it moved - is done by a thread of its own (mvec.c), while the translating thread goes on:
// it cost that thread ~1.2 ms a frame, and where it is the limit FSR 3 and TAA ran slower than native. The draw's
// push constants (MVEC_PUSH bytes) are therefore not known when it is translated: mvec_resolve gives them, waiting
// for the work if need be, to the thread that records the command (record.c rec_CmdPushConstantsMvec).
MvecDrawIn *mvec_draw_begin(uint64_t frame);
uint32_t mvec_draw_commit(void);
void mvec_resolve(uint32_t seq, uint32_t pc[MVEC_PUSH / 4]);
// Every draw handed on so far is done (the translating thread): before guest memory the draws may read changes
// (mvec_guest_write: only when a draw not done yet reads [lo, hi)), at the end of a command list.
void mvec_sync(void);
void mvec_guest_write(uint64_t lo, uint64_t hi);
// A frame's camera, from its scene camera block (the constant buffer at slot 3 that most scene draws share; the scene
// shaders make clip = proj * view * position): the view (rows 0-2, a rigid 3x4) and the projection (rows 7-10, an
// OpenGL-style 4x4, its near plane moving with the camera's distance), row-major as the shaders read them; vp = proj *
// view and its inverse. valid: found and checked against the world camera's projection (rt_world_projection).
typedef struct { float view[12], proj[16], vp[16], inv_vp[16]; bool valid; } MvecCamera;
// The camera of the previous frame (previous) or of the one before it, once its draws are all recorded
const MvecCamera *mvec_camera(bool previous);
// The camera reprojection of the frame being drawn, once its scene is (at the composite): m = the previous frame's
// view-projection * the inverse of this frame's (row-major), which takes this frame's clip position of a point that
// did not move to the previous frame's; jitter = this frame's jitter minus the previous frame's, in the game's NDC
// (from their projections' offsets: rt_persp_offset), what the vectors are cleaned of. false: no camera for either.
bool mvec_reprojection(float m[16], float jitter[2]);
// This frame's camera, for TAA (exec.c mvec_taa) and a temporal upscaler: its jitter (the projection's offset in the
// game's NDC, as mvec_reprojection's), near and far planes and vertical field of view (radians); false: none found yet
bool mvec_camera_now(float jitter[2], float *near_, float *far_, float *fov_y);
// SAVAGEWIND_MVEC_CAMONLY=1: (testing) camera vectors everywhere, the object vectors ignored; 2: where there is an
// object vector, the camera vector minus it (zero on still geometry when both are right)
int mvec_camera_only(void);

void mvec_masked(void);  // a blended effect was drawn with its reactive mask program (statistics)
// The previous frame's history buffer, for MVEC_HISTORY_BINDING (any valid buffer before there is one)
VkDescriptorBufferInfo mvec_history_info(void);
// SAVAGEWIND_MVEC_VIEW=<pixels>: the vectors drawn over the scene (exec.c mvec_scene_view), full colour at that length
// (default 16; negative: raw, red = written, green / blue = |x| / |y| NDC times its size); 0 when off
float mvec_view_enabled(void);
