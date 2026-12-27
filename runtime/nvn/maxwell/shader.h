// Maxwell (GM20B) shader translation to Metal Shading Language (macOS) or Vulkan GLSL (Windows; compiled to
// SPIR-V at runtime with shaderc). ShaderKey.glsl selects the dialect; the MSL output does not depend on it.
//
// GLSL contract (what the Vulkan renderer binds):
//  - `#version 460`, entry point `main`. Descriptor set: vertex 0, fragment 1, compute 0.
//  - hardware cbuf k -> binding k: `layout(std140, set=S, binding=k) uniform CB<k> { uvec4 cb<k>[N]; };`
//    (anonymous block). N = max(cbuf_size[k] / 16, highest constant-index vec4 + 1), and at least 4096 when
//    cbuf_dynamic has bit k (the renderer binds up to 64 KB). Register-indexed reads are clamped to N - 1; those
//    whose register is known at translation time (cbuf_reach) count in cbuf_size instead.
//  - global memory (LDG/STG) -> binding GMEM_BUFFER_INDEX (17):
//    `layout(std430, set=S, binding=17) [readonly] buffer GMem { uint w[]; } gmem_;`, 32-bit words relative to
//    maxwell_gmem_base. `readonly` unless the shader stores (needs vertexPipeline/fragmentStoresAndAtomics then);
//    byte / short stores are atomicAnd + atomicOr on the containing word.
//    With maxwell_gmem_bda, binding 17 is `uniform GMemInfo { uint64_t gmem_addr; uint64_t gmem_size; }` instead, and
//    word i is `buffer_reference GMem { uint v; }` at gmem_addr + i * 4, its address made in 64 bits (GW_(i)).
//    With maxwell_gmem_snap, binding GSNAP_BUFFER_INDEX (21) too: a read-only vertex or fragment stage's copied
//    ranges (`buffer GSnap { uvec4 gs_r[4]; uint w[]; }`), or a compute shader's constant buffers' copies (`buffer
//    GSnap { uint w[]; }`, read at the GSNAP_CS_SPAN past the heap's window).
//  - rscale table -> binding 18: `uniform RScale { vec4 rscale[65]; };` (std140, the MSL buffer 18 contents).
//  - per-draw tint -> binding 19: `uniform Tint { vec4 ltint[2]; };` (fragment, when uses_tint).
//  - texture slot i (ShaderInfo.tex[i]) -> binding 32 + i, a combined image sampler: sampler1D/2D/3D/Cube/
//    1DArray/2DArray/CubeArray, or its *Shadow variant when tex[i].shadow.
//  - vertex inputs `layout(location=i) in vec4|ivec4|uvec4 a<i>;` (key->attr_kind); varyings: location i =
//    generic attribute i, `vec4 v<i>` (fragment side flat / noperspective as in MSL); `invariant gl_Position`;
//    gl_PointSize when writes_point_size. Fragment outputs `layout(location=rt) out vec4|ivec4|uvec4 c<rt>;`,
//    gl_FragDepth when writes_depth.
//  - clip space exactly as the MSL output (key->flip_y / depth_minus_one epilogue unchanged): the renderer uses
//    a negative-height viewport so Vulkan matches Metal's y-up NDC, clip z in [0, 1].
//  - compute: `layout(local_size_x_id = 0, local_size_y_id = 1, local_size_z_id = 2) in;` (spec constants 0..2).
//  - extensions: GL_EXT_shader_explicit_arithmetic_types_int64 (64-bit carry / address math -> shaderInt64),
//    GL_KHR_shader_subgroup_basic/_shuffle/_shuffle_relative (SHFL, FSWZADD lane: fragment/compute subgroup
//    support), GL_EXT_texture_shadow_lod (explicit-LOD array / cube shadow lookups).
//  - not in GLSL: the maxwell_dbg_vs position dump (buffer 29) is MSL only.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { STAGE_VERTEX = 0, STAGE_FRAGMENT = 1, STAGE_GEOMETRY = 2, STAGE_TESS_CTRL = 3, STAGE_TESS_EVAL = 4,
       STAGE_COMPUTE = 5 };

enum { TEXTYPE_1D, TEXTYPE_2D, TEXTYPE_3D, TEXTYPE_CUBE, TEXTYPE_2D_ARRAY, TEXTYPE_CUBE_ARRAY, TEXTYPE_1D_ARRAY,
       TEXTYPE_BUFFER, TEXTYPE_2D_MS };

typedef struct {
    uint8_t attr_kind[32];  // vertex inputs: 0 float, 1 signed int, 2 unsigned int, 3 / 4 signed / unsigned int
                            // the shader reads as float (NVN's *_I2F / *_UI2F formats)
    uint8_t rt_kind[8];     // fragment outputs: 0 float, 1 signed int, 2 unsigned int; 5 / 6 uint 16 / 8-bit, 7 / 8 sint 16 / 8-bit (translate.c)
    bool depth_minus_one;   // NVN depth mode [-1,1]: remap clip z
    bool flip_y;            // lower-left window origin
    uint8_t mvec;           // vertex (GLSL): also the previous frame's position, from the motion history (vulkan/mvec.c):
                            // the body run first with its constant buffers read from the history buffer, both clip
                            // positions to mv_cur / mv_prev (locations 30, 31); only when the push constants' mflag
                            // says the draw moved (else mv_prev is zero, and so is the vector)
    uint8_t mvec_rt;        // fragment (GLSL): 1 + the color location the motion vector goes to (0: none), from mv_cur /
                            // mv_prev: the NDC distance from the previous position; with 0x80: the reactive mask instead
                            // (.z: how much this blended effect covers the pixel, its alpha; no vector); with 0x40: zero
                            // (the camera's motion: what a scene draw writes until its motion program is built,
                            // exec.c draw_) (in the padding: the key's size and layout are unchanged)
    uint32_t vs_out_mask;   // fragment: varyings the vertex shader provides
    uint8_t glsl;           // emit Vulkan GLSL (see the contract above) instead of MSL
    uint8_t point_size;     // vertex, GLSL: the draw is a point list; a shader that writes no point size writes 1.0
                            // (NVN's default size; without maintenance5 Vulkan leaves it undefined)
    uint8_t rt_cap;         // vertex (GLSL): also writes each vertex's position, relative to the frame's ray tracing
                            // origin, to the capture buffer (vulkan/raytrace.c; in the padding, as mvec_rt)
    uint32_t shared_size;   // compute: shared memory bytes (from the program's control section)
} ShaderKey;

typedef struct {
    uint32_t handle_offset;  // byte offset of the texture handle in the bound texture cbuf
    uint8_t type;            // TEXTYPE_*
    bool shadow, is_array, is_image, bindless;
    uint32_t bindless_cbuf, bindless_offset;
} ShaderTexture;

typedef struct {
    int stage;
    char *msl;              // complete MSL or GLSL source (MSL entry "main0", GLSL "main"); NULL on failure
    uint32_t cbuf_mask;     // hardware constant buffers read
    uint32_t cbuf_size[18];
    uint32_t cbuf_dynamic;  // cbufs indexed with a register of unknown value: bind the whole buffer
    uint64_t cbuf_rows[18][4];  // the vec4s of each cbuf read at constant offsets (the first 256; vulkan/mvec.c cb_hash)
    uint32_t cbuf_rows_all;     // cbufs read at an index, or past vec4 255: any of their vec4s may be read
    int ntex;
    ShaderTexture tex[64];
    uint32_t attr_mask;     // vertex: input attributes; fragment: input varyings
    uint32_t out_mask;      // vertex: output varyings; fragment: render targets written
    bool writes_depth, uses_discard, writes_point_size;
    bool mvec;              // a motion vector variant (ShaderKey mvec / mvec_rt): its pipeline layout has the push
                            // constants of the history offsets (vulkan/mvec.c, MVEC_PUSH)
    bool rt_cap;            // a capture variant (ShaderKey rt_cap): its layout has the capture push constants (raytrace.h)
    bool mvec_mask;         // a reactive mask variant (ShaderKey mvec_rt with 0x80): writes the motion target's .z only
    bool mvec_still;        // a still variant (ShaderKey mvec_rt with 0x40): writes zero to the motion target
    bool hdr;               // the HDR tonemap variant: its pipeline layout has the live HDR parameters as push constants
    bool uses_gmem;         // global memory access: bind the guest heap at GMEM_BUFFER_INDEX
    bool writes_gmem;       // ... and stores to it (STG)
    bool uses_tint;         // fragment: reads the per-draw tint (buffer 19, float4[2]) applied to color target 0
    bool uses_rscale;       // reads the resolution-scale table (fragment/compute buffer 18): float4 [0] = render
                            // target scale, [1 + i] = allocation scale of texture i
    uint32_t local_mem;     // bytes of local memory
    uint32_t num_insts;
    char error[256];        // set when translation fails
} ShaderInfo;

// Global memory (LDG/STG) is addressed through one buffer that wraps the guest heap.
#define GMEM_BUFFER_INDEX 17
#define GMEM2_BUFFER_INDEX 20       // (Vulkan) the heap past GMEM_SPLIT: a second binding
#define GMEM_SPLIT 0x68000000ull    // bytes in the first binding; both stay under 2 GB for the whole heap (HEAP_MAX)
#define GMEM_SPLIT_IMPORT 0xC0000000ull  // ... where the heap is two imports (exec.c, #1748): neither is bigger than the
                                    // game's own heap, and the split is on a boundary of the heap copy's chunks
#define GSNAP_BUFFER_INDEX 21       // (Vulkan, read-only global memory) ranges of it copied at translation: exec.c gsnap;
                                    // in a compute shader, its constant buffers' copies (GSNAP_CS_SPAN)
#define GSNAP_CS_SPAN 0x100000u     // ... read at addresses up to this far past the heap's window (maxwell_gmem_base +
                                    // maxwell_gmem_size): exec.c gsnap_cs_prepare
#define GATHER_BIAS_ID 100          // (Vulkan) the specialization constant glsl_gather moves its coordinates by (exec.c vk_gather_spec)
extern uint64_t maxwell_gmem_base, maxwell_gmem_size, maxwell_gmem_split_at;  // (the last: GMEM_SPLIT or GMEM_SPLIT_IMPORT)
// Set by the Vulkan backend before translating: global memory in two bindings (maxStorageBufferRange below the heap),
// read-only global memory through the copied ranges at GSNAP_BUFFER_INDEX (exec.c gsnap; a compute shader, storing or
// not, reads its constant buffers' copies there), or (maxwell_gmem_bda: even
// two bindings can't cover the heap, Turnip's 128 MB) through its buffer device address: binding GMEM_BUFFER_INDEX is
// then a uniform buffer { uint64_t address, size } and every access is checked against that size. All change
// translations.
extern bool maxwell_gmem_split, maxwell_gmem_snap, maxwell_gmem_bda, maxwell_gmem_bda64;
extern bool maxwell_gmem_snap_w;
// Video > Wet grass fix (settings.h wet_fix), set by the Vulkan backend before translating. It changes the
// translations of the game's wet lighting passes only (maxwell_wet_lighting), and is part of their ids
// (shaders.c xlate_id), so each choice keeps its own cached translations of them.
extern bool maxwell_wet_fix;
// Set by the Vulkan backend before translating (AMD's driver): the depth-compare samples of the fragment shaders that
// make them in loops (loop_shadow.h) give their derivatives (translate.c maxwell_dref_grad). Only those shaders'
// translations change, and maxwell_dref_grad_shader is part of their ids (shaders.c xlate_id).
extern bool maxwell_dref_grad;
bool maxwell_dref_grad_shader(const uint8_t *blob, size_t max_size, int stage);
// Set by the Vulkan backend before translating: saturate / fmin / fmax as the driver's plain clamp / min / max,
// without the NaN tests that give them Metal's results on any driver (translate.c plain_helper; RADV only). Part of
// the translations' ids (shaders.c xlate_id), so each choice keeps its own cached translations.
extern bool maxwell_plain_minmax;
// (GLSL) the per-draw tint's code and constants (uses_tint) in fragment shaders: off, as no backend sets a tint yet
// (translate.c).
extern bool maxwell_glsl_tint;
// The lean forms of the GLSL (translate.c), each against the translation as it was before it (benchopt.h xlate_lean,
// to measure and compare them in one run): the interpolation round trip folded, saturate / fmin / fmax plain (where
// maxwell_plain_minmax allows), no tint code.
// maxwell_lean: the forms the process translates with, set at start. maxwell_lean_now: this thread's choice for the
// translation it is making (-1: the process's), set around it by a caller that keeps several kinds.
// Part of the translations' ids (shaders.c xlate_id).
// LAYER: an array texture's layer is not clamped before sampling (Vulkan clamps it). F2I: float -> integer as the
// driver's conversion where maxwell_plain_minmax (RADV: it truncates, saturates and makes a NaN 0, as Maxwell's F2I).
// CBUF: a constant buffer read at a computed offset is declared as words (maxwell_cbuf_flat). IPA_W: an input over
// another input's own w (the multiply by w and by 1 / (input w * w)) written as the one divided by the other.
enum {
    MAXWELL_LEAN_IPA = 1, MAXWELL_LEAN_MINMAX = 2, MAXWELL_LEAN_NO_TINT = 4, MAXWELL_LEAN_LAYER = 8, MAXWELL_LEAN_F2I = 16,
    MAXWELL_LEAN_CBUF = 32, MAXWELL_LEAN_IPA_W = 64, MAXWELL_LEAN_ALL = 127
};
// Set by the Vulkan backend: the device has scalar block layout (Vulkan 1.2 scalarBlockLayout), so a constant buffer
// can be declared as an array of words (MAXWELL_LEAN_CBUF). Part of the translations' ids.
extern bool maxwell_cbuf_flat;
extern int maxwell_lean;
extern __thread int maxwell_lean_now;
int maxwell_lean_forms(void);
bool maxwell_wet_lighting(const uint8_t *blob, size_t max_size, int stage);
// Ray traced sun shadows (vulkan/raytrace.c), set like maxwell_wet_fix: 0 off; 1: the game's deferred sun shadow
// passes (maxwell_rt_shadow_pass) take the traced mask in place of what their cascade lookups give; 2: the darker of
// the two. The mask is a texture at RT_MASK_BINDING of the fragment set, a texel a pixel of the pass (.r: the share of
// its rays that reached the sun, .b: the share that did through an alpha-tested mesh, where the cascades decide, .g: 1
// when it is this frame's). Part of those passes' ids.
extern int maxwell_rt_shadow;
bool maxwell_rt_shadow_pass(const uint8_t *blob, size_t max_size, int stage);
#define RT_MASK_BINDING 95
// ... and the light buffer smoothed (maxwell_rt_lb, with the traced shadows): the game lights the scene at half its
// size and its composition passes (maxwell_rt_comp_pass, all of them) take for each pixel the light of one of the four
// texels around it, the nearest in depth. Its own hard shadow edge hides that; the traced penumbra showed it as
// two-pixel teeth. Their lookups of a texture the mask's size go through rt_lb: where the four texels are at one depth
// (the mask's .a) the four are interpolated, elsewhere the game's choice stands. Part of those passes' ids.
extern int maxwell_rt_lb;
bool maxwell_rt_comp_pass(const uint8_t *blob, size_t max_size, int stage);
// Ray traced reflections (vulkan/raytrace.c), set like maxwell_rt_shadow: the game's light composition passes that
// look a reflection up in the environment cube (maxwell_rt_refl_pass) mix what a traced ray found into it, by how
// sharp the lookup is (its level of detail). The traced colour is a texture at RT_REFL_BINDING of the fragment set, a
// texel a pixel of the pass (.a: how much of it to trust, 0 where the ray found nothing on screen). Part of their ids.
extern int maxwell_rt_refl;
extern char maxwell_rt_refl_max[16];  // (the most of a sharp lookup the traced colour takes, a GLSL float: "0.95f")
bool maxwell_rt_refl_pass(const uint8_t *blob, size_t max_size, int stage);
#define RT_REFL_BINDING 96
// ... and the composition passes of the material classes the game gives no reflection (maxwell_rt_radd_pass) add one:
// the traced colour already weighed by the pixel's gloss (the top 3 bits of the albedo target's alpha, which those
// passes turn into their specular exponent), a texture at RT_RADD_BINDING. maxwell_rt_radd: its strength (0: none).
extern float maxwell_rt_radd;
int maxwell_rt_radd_pass(const uint8_t *blob, size_t max_size, int stage);  // (2: the characters' class)
#define RT_RADD_BINDING 97
// Video > Ray tracing resolution Full: the two reflection textures are the pass's size, not half of it each way (how
// maxwell_rt_refl_pass and maxwell_rt_radd_pass read them). Part of their ids.
extern bool maxwell_rt_refl_full;
// Ray-traced indirect light (vulkan/raytrace.c), set like maxwell_rt_shadow: the game's light composition passes
// (maxwell_rt_gi_pass, all twelve) add the light the nearby surfaces send back, already times the albedo, a texture
// at RT_GI_BINDING half the pass's size each way. Part of their ids.
extern bool maxwell_rt_gi;
extern bool maxwell_rt_ao;  // (and take away the ambient occlusion in its .a)
bool maxwell_rt_gi_pass(const uint8_t *blob, size_t max_size, int stage);
#define RT_GI_BINDING 98
// Ray traced shadows of the local lights (vulkan/raytrace.c), set like maxwell_rt_shadow: the game's local light pass
// (maxwell_rt_ll_pass: one draw a lamp, torch or fire) multiplies its light by what a ray from the pixel to the light
// finds. The frame's structure comes by its address in a small uniform block at RT_LL_BINDING of the fragment set
// (raytrace.h rtr_ll_data). maxwell_rt_ll_near: how far from the light the ray starts (a GLSL float). Part of its id.
extern bool maxwell_rt_ll;
extern char maxwell_rt_ll_near[16];
extern char maxwell_rt_ll_own[16];  // how near the light only solid meshes stop its ray (a GLSL float, metres). Part of its id.
extern int maxwell_rt_ll_rays;       // (testing) rays a pixel of the local light pass, 1 as shipped
extern char maxwell_rt_ll_size[16];  // (testing) the radius of the disc around the light they start from, in metres, 0 as shipped
extern bool maxwell_rt_ll_dbg;  // (SAVAGEWIND_RT_LL_DEBUG, testing: the rays' answers in colours)
extern bool maxwell_rt_ll_spot;         // the spot light too (the Master Cycle Zero's headlight)
extern char maxwell_rt_ll_spot_near[16];
int maxwell_rt_ll_pass(const uint8_t *blob, size_t max_size, int stage);  // 1: lamps and torches, 2: the spot light
#define RT_LL_BINDING 22
// Video > Colour > Light colours (runtime/light_colour.h): the shaders that draw a light the player can colour take
// its matrix from a small uniform block at LC_BINDING of the fragment set (three vec4 rows a kind, then the kinds
// that have a colour, as bits). maxwell_lc_kind: 0 any other shader; 1 the local light pass (a lamp's or a fire's light,
// told apart by the light's own colour); 2 the spot light (the Master Cycle Zero's headlight); 3 what glows of a lamp;
// 4 flames. Always in those shaders' text (the choice is live): part of their ids. With no colour chosen the code is
// one test of the block and the outputs are the game's.
// (testing) maxwell_lc_extra: more shaders, "<fs hash>:<3|4>,..." (SAVAGEWIND_LC_FS). "off": none, the shaders as they
// were before Light colours, to measure what the option costs untouched.
extern const char *maxwell_lc_extra;
int maxwell_lc_kind(const uint8_t *blob, size_t max_size, int stage);
#define LC_BINDING 23
// Video > Stars (settings.h stars), set like maxwell_wet_fix: the night sky's star points' brightness and size
// (1 and 1: the game's). maxwell_stars: 1 their vertex shader, 2 their fragment shader, 0 any other; part of ids.
extern float maxwell_star_gain, maxwell_star_size;
int maxwell_stars(const uint8_t *blob, size_t max_size, int stage);
// Debug: when translating the shader whose code starts at maxwell_dbg_code, output register
// maxwell_dbg_reg as captured after the instruction at maxwell_dbg_pc (greyscale, all targets).
extern const uint8_t *maxwell_dbg_code;
extern uint32_t maxwell_dbg_pc;
extern int maxwell_dbg_reg;
// Debug: the vertex shader at maxwell_dbg_vs writes each vertex's position to buffer 18 (slot iid*8+vid).
extern const uint8_t *maxwell_dbg_vs;
#define DBG_VS_BUFFER_INDEX 29

// code: shader binary (with the 0x50-byte SPH header for graphics stages)
ShaderInfo *maxwell_translate(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key);
void maxwell_free(ShaderInfo *s);
// For caching translations: the bytes of code the translation reads (header and code up to its end), an id of this
// translator's build, and whether debugging switches make the output depend on more than binary and key.
size_t maxwell_binary_size(const uint8_t *code, size_t max_size, int stage);
const char *maxwell_translator_id(void);
// The run-time switches and heap window a translation is made under (translate.c): what a translation of a shader
// that reads global memory depends on besides the binary, the key and the translator's id.
const char *maxwell_translation_variant(void);
bool maxwell_translation_uncacheable(void);
// Disassemble for debugging (writes text to f).
void maxwell_disassemble(const uint8_t *code, size_t max_size, int stage, void *file);
