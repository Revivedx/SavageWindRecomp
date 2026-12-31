// Ray tracing, phase 1: see raytrace.h and docs/research/ray-tracing.md.
//
// Each triangle list of the scene's G-buffer pass is drawn with a capture program (its vertex shader also writes the
// positions, raytrace.h), every frame, into the frame's space: relative to the scene camera's position and along the
// world's axes, so no precision is lost far from the world's origin. A compute pass then traces a ray a pixel against
// the frame's structure and compares what it hits with the game's depth buffer.
//
// The structure (SAVAGEWIND_RT_MODE):
//   1 (default): a bottom-level structure a mesh, kept from frame to frame and refitted to the frame's positions, and a
//      top-level one of them all. A mesh is a draw's index range and vertex streams, and which of the frame's draws of
//      those it is (ord): no draw is matched with "the same object" of the frame before and nothing is told to be
//      static. A refit only needs the same triangles, and the same mesh somewhere else is as good a fit as before.
//   2: the same, every mesh built from nothing every frame (what the refit saves).
//   0: one bottom-level structure of everything, built from nothing every frame (the first version: the reference).
//
// Threads: everything here runs on the thread that translates the game's command lists, but flush_rec, which the
// recorder (record.c) calls in its turn.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL_timer.h>

#include "../../rt.h"
#include "../../settings.h"
#include "../../light_colour.h"
#include "raytrace.h"
#include "rt_glass.h"
#include "mvec.h"
#include "record.h"
#include "vk13.h"

#define VCAP (4u << 20)   // vertices a frame at first (grown by cap_grow, up to VCAP_MAX)
#define VCAP_MAX (16u << 20)
#define ICAP (12u << 20)  // indices a frame
#define MAX_GEO 16384
#define NIDX 3            // index buffers: the CPU fills one while the GPU may still read the last frame's
#define NRES 8            // results in flight
#define QN 8              // timestamps a result: start, built, top level, traced, done, shadows done, late reflections' start, end
#define TRASH 0x7F000000  // rc_off of a draw that was not captured: past the buffer (the program clamps to its last slot)

typedef struct { VkBuffer buf; VkDeviceMemory mem; uint64_t size, addr; void *ptr; } Buf;
#define MESH_CAP (1u << 16)      // slots of the mesh table
#define MESH_MAX (MESH_CAP / 4 * 3)  // ... in use at most, with the marks of the meshes let go
#define PIDX_CAP (32u << 20)     // indices kept for the meshes
#define AS_ARENA (384ull << 20)  // bytes of bottom-level structures at least at first (grown by meshes_reset, up to as_cap_max)
#define SCRATCH_M (96ull << 20)  // build scratch a frame (mode 1 / 2)

typedef struct { uint32_t vfirst, nverts, ifirst, ntris; uint8_t opaque, kind, cull, glow, cover; struct Mesh *mesh; } Geo;
// A mesh's structure (mode 1 / 2). Its indices are copied once (rebased to its lowest); the draw is told apart from a
// different mesh at the same address by a hash of some of them.
typedef struct Mesh {
    uint64_t key;  // rtr_capture's geo and ord mixed; 0: free
    VkAccelerationStructureKHR as;
    uint64_t as_addr, as_size, build_scratch, update_scratch, ihash;
    uint64_t seen, drawn;    // the last frame a draw asked for it / it was built or refitted
    uint64_t seen_ns;        // (and when)
    uint64_t as_off, as_room;  // its structure's place in the arena
    uint32_t ifirst, count, lo, nverts;  // (count, nverts: of all its instances)
    uint32_t stride;                     // vertices an instance
    uint32_t vcrc;                       // its first vertices' checksum (rt_glass.h)
    uint8_t glass;                       // 0: not asked yet, 1: no, 2: window glass
    uint8_t opaque, built;
} Mesh;
typedef struct {
    uint64_t seq, frame, fs, blas_bytes, scratch_bytes;
    uint32_t ngeo, tris, verts, ncam, tris_shadow, n_built, tris_built, n_wait, meshes, resets;
    int slot;
    bool shot, used, sun;
    uint32_t w, h;
} Res;

static struct {
    PFN_vkCreateAccelerationStructureKHR create;
    PFN_vkDestroyAccelerationStructureKHR destroy;
    PFN_vkGetAccelerationStructureBuildSizesKHR sizes;
    PFN_vkCmdBuildAccelerationStructuresKHR build;
    PFN_vkGetAccelerationStructureDeviceAddressKHR as_addr;
    PFN_vkCmdWriteAccelerationStructuresPropertiesKHR props;
    PFN_vkGetBufferDeviceAddress buf_addr;
} fn;
static int wanted = -1;
static bool dev_ok, inited;
static Buf cap, idx[NIDX], blas_buf, tlas_buf, scratch, inst_buf, stats, stats_host, shot_host;
static uint64_t idx_seq[NIDX];
static int ring;
static VkAccelerationStructureKHR blas, tlas;
static Geo *geos;
static uint32_t ngeo, vcur, icur, ncam, tris_shadow;
static uint32_t vcap = VCAP;  // the vertices the capture buffer holds
static uint64_t vwant;        // the vertices of all of the frame's draws, with those that found no room
static uint32_t sh_lost;      // the shadow maps' triangles that found no room this frame
static uint64_t cur_frame = ~0ull, flushed_frame = ~0ull, n_flush, n_full, n_dropped, n_badcam;
static bool have_origin, have_scene;
static double origin[3];
static float scene_m[16];
static const float *memo_cam;
static float memo_blk[44], memo_m[16], scene_p[2];
static int memo_kind;
static bool have_eye;
static double eye_rt[9], eye_pos[3];
static bool memo_ok;
static VkDescriptorPool dpool;
static VkDescriptorSetLayout dlayout;
static VkPipelineLayout playout;
static VkPipeline pipe;
static VkDescriptorSet dsets[NRES];
static VkImage img;
static VkDeviceMemory img_mem;
static VkImageView img_view;
static uint32_t img_w, img_h;
static VkQueryPool qpool, cpool;
static Res res[NRES];
static int res_next;
static int shot_every, log_every = 60, fast_trace, compact;
static struct { double blas, tlas, trace; uint64_t n; } tsum;
static int mode = 1;
// The traced sun shadow mask, and the direction to the sun in the frame's space (from a shadow map's camera)
// (mask: what the rays give, with the view depth in .a; maskf: that filtered, what the game's passes read)
static VkImage mask, maskf, maskh;  // (maskh: the frame before's maskf, for the filter's accumulation)
static VkDeviceMemory mask_mem, maskf_mem, maskh_mem;
static VkImageView mask_view, maskf_view, maskh_view;
static VkPipeline blur_pipe;
static VkDescriptorSet bsets[NRES];
static uint32_t mask_w, mask_h;
static VkPipeline shadow_pipe;
static VkDescriptorSet ssets[NRES];
static float sun[3];
static bool have_sun;
static struct { double t, refl, late; uint64_t n, n_late; } ssum;  // (GPU ms: shadows, reflections at the flush and again)
// Reflections: the traced colours (refl), the previous frame's lit scene (prev) and where that frame's camera was
static VkImage refl, prev_img, radd, rhist;  // (rhist: the frame before's reflections, for their accumulation)
static VkDeviceMemory refl_mem, prev_mem, radd_mem, rhist_mem;
static uint32_t refl_w, refl_h;  // (the three reflection images' size: the scene's, or half of it each way)
static bool refl_full;           // Video > Ray tracing resolution: Full (maxwell_rt_refl_full, from the start)
static VkImageView refl_view, prev_view, radd_view, rhist_view, albedo_next;
static uint32_t prev_w, prev_h;
static VkFormat prev_fmt;
static uint64_t prev_img_frame = ~0ull, prev_cam_frame = ~1ull;

static double prev_rt[9], prev_pos[3];
static float prev_proj[16], scene_proj[16];
static VkDescriptorSetLayout rlayout;
static VkPipelineLayout rplayout;
static VkPipeline refl_pipe;
static VkDescriptorSet rsets[NRES];
// The late pass's sets (rtr_reflect_late, after the water is drawn): the same frame's flush pass bound rsets[slot] and
// gsets[slot] earlier in the same submission, and writing them again there while that command buffer was pending
// (VUID-vkUpdateDescriptorSets-None-03047) gave the flush pass's dispatches the late pass's descriptors, or half of
// them: on AMD's RDNA 4 driver a GPU page fault right after the reflections of the first frame (#1262)
static VkDescriptorSet rsets_late[NRES], gsets_late[NRES];
// The colour cache (the reflections of what is not on screen): CC_K cells a triangle of every kept mesh, at the mesh's
// place in the kept indices (a third of it: the instance's custom index), each the lit colour the triangle's part had
// when it was last seen on screen. fresh: the ranges of the meshes made since the last flush, cleared there.
#define CC_K 4
static Buf ccache;
static VkPipeline fill_pipe;
// Indirect light (Video > Ray-traced indirect light): the light the nearby surfaces send back, at half the scene's
// size (gi), kept for the next frame's accumulation (gihist); the composition passes add it (maxwell_rt_gi).
static VkImage gi, gihist;
static VkDeviceMemory gi_mem, gihist_mem;
static VkImageView gi_view, gihist_view;
static uint32_t gi_w, gi_h;
static VkPipeline gi_pipe;
static VkDescriptorSet gsets[NRES];
static uint32_t *fresh, n_fresh, fresh_cap;
static bool cc_all = true;
static bool late_pending, hist_pending;
static uint32_t flush_ninst;     // the instances of the frame's top level so far (the late draws' follow)
static uint64_t late_frame = ~8ull;  // the last frame the reflections were traced again
static int cc_on = -1;  // SAVAGEWIND_RT_REFL_CACHE=0: none (only what is on screen is reflected)
static struct { uint32_t draws, verts; } late, late_log;  // scene draws after the frame's structure was built
static uint64_t cpu_ns, cpu_ns_log;  // the translating thread's time in here this frame (captures and the flush)
static Mesh *meshes;
static uint32_t n_meshes, n_tomb, pidx_cur, n_resets, scratch_align = 256, sweep_at;
static uint64_t as_cur, as_used, n_evicted, as_cap_max;
static bool mesh_bad;  // (mesh_get's draw is one the structures can't hold at all, not one without room)
static bool as_grow;  // (a mesh found no room in the structures' arena: the next reset makes it bigger)
#define TOMB 2ull          // (a key: a mesh let go; real keys are odd)
#define KEEP_FRAMES 240    // a mesh no draw asked for in this many frames is let go
#define KEEP_NS 4000000000ull  // ... and in this long (240 frames is under a second at 280 fps)
static uint64_t frame_ns;  // when this frame began
// The local lights of the frame (lamps, torches, fires: the draws of the game's local light pass, rtr_ll_light), for the
// reflections' rays: where each is, in the world, its colour and its source's size. ll_buf: a list a pass in flight
// (NRES slots, the flush's and the late pass's), written when the pass is set up.
#define LL_MAX 64
#define LL_ROOM 4096  // (bytes a list: a count, then LL_MAX of two vec4)
static struct { double pos[3]; float radius, col[3], size; } lamps[LL_MAX];
static uint32_t n_lamps;
static uint64_t lamps_frame = ~0ull;
static Buf ll_buf;
// A lamp's own housing (Video > Ray-traced lamp and torch shadows). The light of a wall lantern sits inside a metal
// housing whose faces look at it, so its ray was stopped a hand away and the lamp lit nothing. Each pass asks, for
// every light of the frame, which solid mesh it meets within OWN_R along both ways of an axis (k_own_src): the light is
// inside that mesh, its housing. A wall the lamp hangs on is on one side only. Those meshes are not "solid" (instance
// mask 8) in the frames after, and near the light only solid meshes stop its rays (translate.c rt_ll_vis).
// A known housing has mask 16 instead, which this pass's rays see too: with mask 8 alone it stopped finding the
// housing it had just set aside, forgot it 30 frames later, and the lamp lost its light for a few frames each time
// (in a house with 9 such lamps: found in 5 passes of every 26).
// own_buf: a region a result slot: a count, then for each light its place (vec4) and what it found (uvec4, the
// instance's custom index + 1 for each axis, 0: none). Written here, filled in by the pass, read with its results.
#define OWN_R 0.4f
#define OWN_ROOM 4096
#define OWN_TAB 1024
static Buf own_buf;
static VkPipeline own_pipe;
static VkDescriptorSet own_sets[NRES];
static struct { uint32_t id; uint64_t frame; } own_tab[OWN_TAB];
static void own_add(uint32_t id) {
    for (uint32_t h = id * 2654435761u >> 22, k = 0; k < 8; k++, h = (h + 1) & (OWN_TAB - 1))
        if (own_tab[h].id == id || own_tab[h].frame + 30 < cur_frame) { own_tab[h].id = id, own_tab[h].frame = cur_frame; return; }
}
static bool own_has(uint32_t id) {
    for (uint32_t h = id * 2654435761u >> 22, k = 0; k < 8; k++, h = (h + 1) & (OWN_TAB - 1))
        if (own_tab[h].id == id) return own_tab[h].frame + 30 >= cur_frame;
    return false;
}
static const char *k_own_src =
    "#version 460\n"
    "#extension GL_EXT_ray_query : require\n"
    "layout(local_size_x = 64) in;\n"
    "layout(set = 0, binding = 0) uniform accelerationStructureEXT tlas;\n"
    "struct Lamp { vec4 pos; uvec4 own; };\n"
    "layout(set = 0, binding = 3, std430) buffer Own { uint n; uint pad[3]; Lamp lamp[]; };\n"
    "layout(push_constant, std430) uniform PC { float reach; uint mask; };\n"
    "int met(vec3 o, vec3 d) {\n"
    "  rayQueryEXT q;\n"
    "  rayQueryInitializeEXT(q, tlas, gl_RayFlagsCullNoOpaqueEXT | gl_RayFlagsCullBackFacingTrianglesEXT, mask, o, 0.0, d, reach);\n"
    "  while (rayQueryProceedEXT(q)) {}\n"
    "  if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT) return -1;\n"
    "  return rayQueryGetIntersectionInstanceCustomIndexEXT(q, true);\n"
    "}\n"
    "void main() {\n"
    "  uint i = gl_GlobalInvocationID.x;\n"
    "  if (i >= n) return;\n"
    "  vec3 o = lamp[i].pos.xyz;\n"
    "  uvec3 r = uvec3(0u);\n"
    "  for (int a = 0; a < 3; a++) {\n"
    "    vec3 ax = vec3(a == 0, a == 1, a == 2);\n"
    "    int p = met(o, ax);\n"
    "    if (p >= 0 && met(o, -ax) == p) r[a] = uint(p) + 1u;\n"
    "  }\n"
    "  lamp[i].own = uvec4(r, 0u);\n"
    "}\n";
static float ll_glow = 1.0f;  // SAVAGEWIND_RT_LL_GLOW=<x>: how bright a light's source is in the reflections (0: none)

// Room let go in the two arenas, taken again first-fit (a mesh that comes back asks for the sizes it had)
typedef struct { uint64_t off, size; } Hole;
static Hole *holes[2];  // [0] structures (bytes), [1] indices
static uint32_t n_holes[2], holes_cap[2];
static Buf pidx, as_arena, inst_ring[NIDX];
static struct { uint64_t geo, frame; uint32_t n; } *ords;  // how many draws of a mesh so far this frame
// Replaced meshes: the structure destroyed, and its room in the arena and in the index buffer given back, once no
// submission uses them. A mesh is replaced when its draw's indices change, so it was built or refit last frame, and
// that submission can still be running (GPU overlap). Room given back at once went to the next new mesh of the frame,
// whose indices the CPU writes straight into the host-visible index buffer: under the running refit, which then read
// another mesh's indices (up to 2^21 past its first vertex) and fetched vertices out of the capture buffer. GPU page
// faults and device lost on AMD (#1262, #1277, #1291), most of all right after a save is loaded (every mesh new).
static struct { VkAccelerationStructureKHR as; uint64_t seq, as_off, as_room; uint32_t ifirst, count; } *dead;
static uint32_t n_dead, dead_cap;
static uint32_t build_budget = 600000;  // triangles built from nothing a frame (mode 1); the rest wait a frame

// Video > Ray tracing and its rows (settings.h rt...). SAVAGEWIND_RT set (testing): the variables alone say what is
// on, as before there were settings.
static bool from_env(void) { return getenv("SAVAGEWIND_RT") != NULL; }
// (the rows as they were when the device was made: what this process runs with)
static struct { bool rt, shadows, reflections, opaque, indirect, offscreen, local, ao; int resolution; } started;
bool rtr_wanted(void) {
    if (wanted < 0) {
        wanted = getenv("SAVAGEWIND_RT") ? atoi(getenv("SAVAGEWIND_RT")) > 0 : g_settings.rt;
        started.rt = g_settings.rt, started.shadows = g_settings.rt_shadows, started.reflections = g_settings.rt_reflections;
        started.opaque = g_settings.rt_opaque, started.indirect = g_settings.rt_indirect;
        started.offscreen = g_settings.rt_offscreen, started.resolution = g_settings.rt_resolution, started.local = g_settings.rt_local;
        started.ao = g_settings.rt_ao;
    }
    return wanted;
}
static bool supported;
// The rows that take effect from the next start differ from what this process started with (main.c: PLAY on the start
// screen, whose window made the device, then starts Savage Wind again straight into the game; #1363). Turning
// opaque reflections, indirect light or off-screen reflections off is at once; the samples and distance are too.
bool rtr_restart_needed(void) {
    if (wanted < 0 || from_env() || !supported) return false;
    if (g_settings.rt != started.rt) return true;
    if (!g_settings.rt) return false;
    return g_settings.rt_shadows != started.shadows || g_settings.rt_reflections != started.reflections ||
           g_settings.rt_resolution != started.resolution || (g_settings.rt_opaque && !started.opaque) ||
           // (indirect light and ambient occlusion share a pass and its readers: with either on at the start, the
           //  other turns on at once)
           ((g_settings.rt_indirect || g_settings.rt_ao) && !started.indirect && !started.ao) ||
           (g_settings.rt_offscreen && !started.offscreen) ||
           g_settings.rt_local != started.local;
}
// The game runs with ray tracing as it started (the F1 menu and the game's Options grey its rows and the presets of
// the other kind: changing it takes the start screen, #1363)
bool rtr_started_with(void) { return wanted > 0 && supported; }
void rtr_set_supported(bool can) { supported = can; }
bool rtr_supported(void) { return supported; }
bool rtr_on(void) { return dev_ok; }
static int shadow_mode = -1;  // SAVAGEWIND_RT_SHADOWS
static int shadow_env(void) {
    if (shadow_mode < 0) { const char *e = getenv("SAVAGEWIND_RT_SHADOWS"); shadow_mode = e ? atoi(e) : !from_env() && g_settings.rt_shadows ? 4 : 0; }
    return shadow_mode;
}
// Window glass lets the sun's rays through (rt_glass.h): with ray-traced shadows, unless SAVAGEWIND_RT_GLASS=0 (for
// telling a problem of this from another: glass then stops the sun, as it did before 0.8.0).
static const uint8_t *vb0;  // the first vertex buffer of the draw being captured (rtr_first_vertices)
static uint64_t vb0_size;
void rtr_first_vertices(const void *p, uint64_t size) { vb0 = p, vb0_size = size; }
static bool glass_wanted(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("SAVAGEWIND_RT_GLASS"); on = (!e || atoi(e)) && shadow_env(); }
    return on;
}
// The reflections' pass runs for either of Ray-traced reflections (into the game's own: water, wet and polished
// ground) and Reflections on opaque surfaces (added where the game has none: metal gear, shiny materials).
bool rtr_reflections(void) {
    static int v = -1;
    if (v < 0) v = getenv("SAVAGEWIND_RT_REFLECT") ? atoi(getenv("SAVAGEWIND_RT_REFLECT")) > 0 : !from_env() && (g_settings.rt_reflections || g_settings.rt_opaque);
    return dev_ok && mode && (v || rtr_indirect());
}
// The reflections themselves (rtr_reflections can be on for the indirect light alone)
static bool refl_wanted(void) {
    static int v = -1;
    if (v < 0) v = getenv("SAVAGEWIND_RT_REFLECT") ? atoi(getenv("SAVAGEWIND_RT_REFLECT")) > 0 : !from_env() && (g_settings.rt_reflections || g_settings.rt_opaque);
    return v;
}
// Video > Ray-traced ambient occlusion: its strength, 0 off (SAVAGEWIND_RT_AO=<strength>, testing). It comes from
// the indirect light's rays, in its image's .a, so that pass runs for either.
float rtr_ao(void) {
    static float v = -1;
    if (v < 0) v = getenv("SAVAGEWIND_RT_AO") ? (float)atof(getenv("SAVAGEWIND_RT_AO")) : !from_env() && g_settings.rt_ao ? 0.7f : 0;
    return dev_ok && mode ? v : 0;
}
// (the indirect light itself, of that pass: off when only the ambient occlusion started it, or turned off since)
static bool gi_light(void) {
    if (from_env() || getenv("SAVAGEWIND_RT_GI")) return getenv("SAVAGEWIND_RT_GI") && atoi(getenv("SAVAGEWIND_RT_GI")) > 0;
    return g_settings.rt_indirect;
}
// Video > Ray-traced indirect light (SAVAGEWIND_RT_GI=1, testing). It runs with the reflections' pass: their
// structure, their late trace and their images of the frame before.
bool rtr_indirect(void) {
    static int v = -1;
    if (v < 0) v = getenv("SAVAGEWIND_RT_GI") ? atoi(getenv("SAVAGEWIND_RT_GI")) > 0 : !from_env() && g_settings.rt_indirect;
    return dev_ok && mode && (v || rtr_ao() > 0);
}
// Video > Ray-traced lamp and torch shadows (SAVAGEWIND_RT_LL=1, testing): the game's local light pass traces a ray from
// each pixel to its light (maxwell/shader.h maxwell_rt_ll) against the frame's structure.
bool rtr_local_shadows(void) {
    static int v = -1;
    if (v < 0) v = getenv("SAVAGEWIND_RT_LL") ? atoi(getenv("SAVAGEWIND_RT_LL")) > 0 : !from_env() && g_settings.rt_local;
    return dev_ok && mode && v;
}
int rtr_shadows(void) { return !dev_ok || !mode || !shadow_env() ? 0 : shadow_env() == 2 ? 2 : 1; }
bool rtr_shadow_passes(void) {
    static int v = -1;
    if (v < 0) v = getenv("SAVAGEWIND_RT_SHADOW") != NULL || rtr_shadows();
    return v;
}
bool rtr_pending(void) { return ngeo != 0 && flushed_frame != cur_frame; }

static struct { uint32_t draws, verts, dw; uint64_t fs; } left[7], left_log[7];
void rtr_left_out(int why, uint32_t count, bool depth_write, uint64_t fs) {
    left[why].draws++, left[why].verts += count, left[why].dw += depth_write;
    if (depth_write || !left[why].fs) left[why].fs = fs;
}

void rtr_device_ready(bool have) {
    if (!have) return;
#define LOAD(field, name) fn.field = (PFN_##name)vkGetDeviceProcAddr(g_vk.dev, #name)
    LOAD(create, vkCreateAccelerationStructureKHR);
    LOAD(destroy, vkDestroyAccelerationStructureKHR);
    LOAD(sizes, vkGetAccelerationStructureBuildSizesKHR);
    LOAD(build, vkCmdBuildAccelerationStructuresKHR);
    LOAD(as_addr, vkGetAccelerationStructureDeviceAddressKHR);
    LOAD(props, vkCmdWriteAccelerationStructuresPropertiesKHR);
    LOAD(buf_addr, vkGetBufferDeviceAddress);
    if (!fn.buf_addr) fn.buf_addr = (PFN_vkGetBufferDeviceAddress)vkGetDeviceProcAddr(g_vk.dev, "vkGetBufferDeviceAddressKHR");
#undef LOAD
    dev_ok = fn.create && fn.destroy && fn.sizes && fn.build && fn.as_addr && fn.props && fn.buf_addr;
    const char *e;
    if ((e = getenv("SAVAGEWIND_RT_SHOT"))) shot_every = atoi(e);
    if ((e = getenv("SAVAGEWIND_RT_LOG")) && atoi(e) > 0) log_every = atoi(e);
    fast_trace = (e = getenv("SAVAGEWIND_RT_BUILD")) && !strcmp(e, "trace");
    compact = getenv("SAVAGEWIND_RT_COMPACT") != NULL;
    if ((e = getenv("SAVAGEWIND_RT_MODE"))) mode = atoi(e);
    if ((e = getenv("SAVAGEWIND_RT_BUILD_BUDGET")) && atoi(e) > 0) build_budget = (uint32_t)atoi(e);
    VkPhysicalDeviceAccelerationStructurePropertiesKHR ap = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &ap};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
    if (ap.minAccelerationStructureScratchOffsetAlignment > scratch_align) scratch_align = ap.minAccelerationStructureScratchOffsetAlignment;
    // (the translator's setup ran before the device was made: the game's shadow passes' variant is chosen here,
    //  before any shader is translated or read from the cache)
    maxwell_rt_shadow = rtr_shadows();
    // SAVAGEWIND_RT_LIGHT_SMOOTH=0: the light buffer as the game reads it (shader.h maxwell_rt_lb)
    maxwell_rt_lb = maxwell_rt_shadow && !(getenv("SAVAGEWIND_RT_LIGHT_SMOOTH") && !atoi(getenv("SAVAGEWIND_RT_LIGHT_SMOOTH")));
    maxwell_rt_refl = !rtr_reflections() || !refl_wanted() ? 0 : getenv("SAVAGEWIND_RT_REFLECT") ? atoi(getenv("SAVAGEWIND_RT_REFLECT")) : from_env() || g_settings.rt_reflections;
    // Video > Ray-traced indirect light: the composition passes add it (shader.h maxwell_rt_gi)
    maxwell_rt_gi = rtr_indirect();
    maxwell_rt_ao = rtr_ao() > 0;
    // Video > Ray-traced lamp and torch shadows: the local light pass traces them (shader.h maxwell_rt_ll).
    // SAVAGEWIND_RT_LL_NEAR=<m>: how far from the light the rays start
    maxwell_rt_ll = rtr_local_shadows();
    maxwell_rt_ll_dbg = getenv("SAVAGEWIND_RT_LL_DEBUG") != NULL;
    // (testing) SAVAGEWIND_RT_LL_SPOT=0: the spot light (the Master Cycle Zero's headlight) as the game draws it;
    // SAVAGEWIND_RT_LL_SPOT_NEAR=<m>: how far from the lamp its rays start
    if (getenv("SAVAGEWIND_RT_LL_SPOT")) maxwell_rt_ll_spot = atoi(getenv("SAVAGEWIND_RT_LL_SPOT")) != 0;
    if (getenv("SAVAGEWIND_RT_LL_SPOT_NEAR")) snprintf(maxwell_rt_ll_spot_near, sizeof maxwell_rt_ll_spot_near, "%.3ff", fmin(fmax(atof(getenv("SAVAGEWIND_RT_LL_SPOT_NEAR")), 0.0), 10.0));
    // (testing soft edges) SAVAGEWIND_RT_LL_RAYS=<1..16>: rays a pixel; SAVAGEWIND_RT_LL_SIZE=<m>: the radius of the
    // disc around the light they start from (0: all from the light, a hard edge)
    if (getenv("SAVAGEWIND_RT_LL_RAYS")) maxwell_rt_ll_rays = atoi(getenv("SAVAGEWIND_RT_LL_RAYS")) < 1 ? 1 : atoi(getenv("SAVAGEWIND_RT_LL_RAYS")) > 16 ? 16 : atoi(getenv("SAVAGEWIND_RT_LL_RAYS"));
    if (getenv("SAVAGEWIND_RT_LL_SIZE")) snprintf(maxwell_rt_ll_size, sizeof maxwell_rt_ll_size, "%.3ff", fmin(fmax(atof(getenv("SAVAGEWIND_RT_LL_SIZE")), 0.0), 2.0));
    // (testing) SAVAGEWIND_RT_LL_OWN=<m>: how near the light only solid meshes stop it (0: as before 0.7.3, every mesh)
    if (getenv("SAVAGEWIND_RT_LL_OWN")) snprintf(maxwell_rt_ll_own, sizeof maxwell_rt_ll_own, "%.3ff", fmin(fmax(atof(getenv("SAVAGEWIND_RT_LL_OWN")), 0.0), 2.0));
    if (getenv("SAVAGEWIND_RT_LL_NEAR")) snprintf(maxwell_rt_ll_near, sizeof maxwell_rt_ll_near, "%.3ff", fmin(fmax(atof(getenv("SAVAGEWIND_RT_LL_NEAR")), 0.0), 10.0));
    // Video > Ray tracing resolution (SAVAGEWIND_RT_REFL_FULL=1, testing): the reflections traced at the scene's size;
    // the composition passes read them by it (shader.h maxwell_rt_refl_full)
    refl_full = getenv("SAVAGEWIND_RT_REFL_FULL") ? atoi(getenv("SAVAGEWIND_RT_REFL_FULL")) != 0 : !from_env() && g_settings.rt_resolution == 1;
    maxwell_rt_refl_full = rtr_reflections() && refl_full;
    // SAVAGEWIND_RT_REFL_MAX=<0..1>: the most of a sharp reflection lookup the traced colour takes (0.95: still water a mirror)
    if (getenv("SAVAGEWIND_RT_REFL_MAX")) snprintf(maxwell_rt_refl_max, sizeof maxwell_rt_refl_max, "%.3ff", fmin(fmax(atof(getenv("SAVAGEWIND_RT_REFL_MAX")), 0.0), 1.0));
    // Video > Reflections on opaque surfaces: the classes without a reflection add the traced one (maxwell_rt_radd)
    maxwell_rt_radd = !rtr_reflections() || !refl_wanted() ? 0 : getenv("SAVAGEWIND_RT_REFL_ADD") ? (float)atof(getenv("SAVAGEWIND_RT_REFL_ADD"))
                    : from_env() || g_settings.rt_opaque ? 0.5f : 0.0f;
    LOG("[rt] ray tracing %s (mode %d, build: %s%s; shadow passes %s)\n", dev_ok ? "on" : "off: a command is missing", mode,
        fast_trace ? "fast trace" : "fast build", compact ? ", compaction size asked" : "", rtr_shadow_passes() ? "captured" : "not captured");
}

// ---- memory (its own allocations: buffers whose addresses are taken need memory made for that)
static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return ~0u;
}

static void buf_free(Buf *b) {
    if (!b->buf) return;
    vkDestroyBuffer(g_vk.dev, b->buf, NULL);
    vkFreeMemory(g_vk.dev, b->mem, NULL);
    *b = (Buf){0};
}

static bool buf_try_make(Buf *b, uint64_t size, VkBufferUsageFlags usage, bool host);

static void buf_make(Buf *b, uint64_t size, VkBufferUsageFlags usage, bool host) {
    if (!buf_try_make(b, size, usage, host)) FATAL("[rt] no memory for a ray tracing buffer (%llu MB)\n", (unsigned long long)(size >> 20));
}

// A buffer, or false with nothing made (no memory for it)
static bool buf_try_make(Buf *b, uint64_t size, VkBufferUsageFlags usage, bool host) {
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VK_CHECK(vkCreateBuffer(g_vk.dev, &bi, NULL, &b->buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g_vk.dev, b->buf, &mr);
    uint32_t t = ~0u;
    if (host) {
        t = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (t == ~0u) t = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    } else {
        t = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (t == ~0u) FATAL("[rt] no memory type for a ray tracing buffer\n");
    VkMemoryAllocateFlagsInfo fl = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &fl, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (vkAllocateMemory(g_vk.dev, &ai, NULL, &b->mem) != VK_SUCCESS) {
        vkDestroyBuffer(g_vk.dev, b->buf, NULL);
        *b = (Buf){0};
        return false;
    }
    VK_CHECK(vkBindBufferMemory(g_vk.dev, b->buf, b->mem, 0));
    b->size = size;
    b->ptr = NULL;
    if (host) VK_CHECK(vkMapMemory(g_vk.dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->ptr));
    VkBufferDeviceAddressInfo da = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b->buf};
    b->addr = fn.buf_addr(g_vk.dev, &da);
    return true;
}

// Everything submitted so far is done on the GPU (before something it may use is destroyed; what is recorded for the
// pending submission and not submitted must not use it)
static void wait_idle(void) {
    uint64_t s = vk_pending_seq();
    if (s > 1) vk_wait_seq(s - 1);
}

// An image let go: destroyed once the pending submission is done, not at once. Passes already recorded for it (the
// lighting reading the reflections and the indirect light) may use it, and wait_idle does not cover them: a flush that
// came late in the frame, for a target of half the size, destroyed the images they read and the device was lost (#1686).
// (vk_defer_image is for VMA's allocations: these have memory of their own)
static struct { VkImage im; VkImageView view; VkDeviceMemory mem; uint64_t seq; } *old_img;
static uint32_t n_old_img, old_img_cap;
static void image_retire(VkImage *im, VkImageView *view, VkDeviceMemory *mem) {
    if (n_old_img == old_img_cap) old_img = realloc(old_img, sizeof *old_img * (old_img_cap = old_img_cap ? old_img_cap * 2 : 16));
    old_img[n_old_img].im = *im, old_img[n_old_img].view = *view, old_img[n_old_img].mem = *mem;
    old_img[n_old_img++].seq = vk_pending_seq();
    *im = VK_NULL_HANDLE, *view = VK_NULL_HANDLE, *mem = VK_NULL_HANDLE;
}
static void images_free_old(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < n_old_img; i++) {
        if (vk_completed_seq() < old_img[i].seq) { old_img[n++] = old_img[i]; continue; }
        vkDestroyImageView(g_vk.dev, old_img[i].view, NULL);
        vkDestroyImage(g_vk.dev, old_img[i].im, NULL);
        vkFreeMemory(g_vk.dev, old_img[i].mem, NULL);
    }
    n_old_img = n;
}

static const char *k_check_src =
    "#version 460\n"
    "#extension GL_EXT_ray_query : require\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform accelerationStructureEXT tlas;\n"
    "layout(set = 0, binding = 1) uniform sampler2D depth_tex;\n"
    "layout(set = 0, binding = 2, rgba8) uniform writeonly image2D out_img;\n"
    "layout(set = 0, binding = 3, std430) buffer Stats { uint st[16]; };\n"
    "layout(push_constant, std430) uniform PC { float m[16]; ivec2 size; int flip_y; int depth01; float p22; float p23; };\n"
    // (the point of the pixel n at clip w, as the capture programs place their vertices; the view depth of an NDC z)
    "vec3 point(vec2 n, float w) {\n"
    "  vec4 c = vec4(n * w, 0.0, w);\n"
    "  return vec3(dot(vec4(m[0], m[1], m[2], m[3]), c), dot(vec4(m[4], m[5], m[6], m[7]), c),\n"
    "              dot(vec4(m[8], m[9], m[10], m[11]), c)) + vec3(m[12], m[13], m[14]);\n"
    "}\n"
    "float clip_w(float z) { return p23 / (z + p22); }\n"
    "bool trace(vec3 o, vec3 d, uint flags, out float t, out uint id) {\n"
    "  rayQueryEXT q;\n"
    "  rayQueryInitializeEXT(q, tlas, flags | gl_RayFlagsCullBackFacingTrianglesEXT, 1u, o, 0.0, d, 1.0);\n"
    "  while (rayQueryProceedEXT(q)) {}\n"
    "  if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT) { t = 1.0; id = 0u; return false; }\n"
    "  t = rayQueryGetIntersectionTEXT(q, true);\n"
    "  id = uint(rayQueryGetIntersectionGeometryIndexEXT(q, true)) * 2654435761u + uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, true)) * 40503u;\n"
    "  return true;\n"
    "}\n"
    // (an alpha-tested triangle on the ray where the depth buffer says: the pixel is one its texture kept, behind
    //  others whose texture let it through)
    "bool alpha_at(vec3 o, vec3 d, vec3 pg, float tol) {\n"
    "  rayQueryEXT q;\n"
    "  rayQueryInitializeEXT(q, tlas, gl_RayFlagsCullOpaqueEXT | gl_RayFlagsCullBackFacingTrianglesEXT, 1u, o, 0.0, d, 1.0);\n"
    "  bool found = false;\n"
    "  while (rayQueryProceedEXT(q)) {\n"
    "    if (rayQueryGetIntersectionTypeEXT(q, false) != gl_RayQueryCandidateIntersectionTriangleEXT) continue;\n"
    "    if (length(o + d * rayQueryGetIntersectionTEXT(q, false) - pg) / tol < 0.02) found = true;\n"
    "  }\n"
    "  return found;\n"
    "}\n"
    "void main() {\n"
    "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
    "  if (any(greaterThanEqual(p, size))) return;\n"
    "  float d = texelFetch(depth_tex, p, 0).r;\n"
    "  vec2 n = (vec2(p) + 0.5) / vec2(size) * 2.0 - 1.0;\n"
    "  if ((flip_y & 1) != 0) n.y = -n.y;\n"
    "  vec3 p0 = point(n, clip_w(-1.0)), p1 = point(n, clip_w(1.0));\n"
    "  vec3 pg = point(n, clip_w(d * 2.0 - 1.0));\n"
    "  vec3 dir = p1 - p0;\n"
    "  float ta, to; uint ia, io;\n"
    "  bool ha = trace(p0, dir, gl_RayFlagsOpaqueEXT, ta, ia);\n"             // every triangle
    "  bool ho = trace(p0, dir, gl_RayFlagsCullNoOpaqueEXT, to, io);\n"       // without the alpha-tested ones
    "  bool sky = d >= 0.9999999;\n"
    "  float dg = length(pg - p0), tol = max(dg, 0.25);\n"
    "  float ea = length(p0 + dir * ta - pg) / tol, eo = length(p0 + dir * to - pg) / tol;\n"
    "  atomicAdd(st[0], 1u);\n"
    "  if (d <= 0.0) atomicAdd(st[2], 1u);\n"
    "  vec3 col;\n"
    "  if (sky) {\n"
    "    atomicAdd(st[1], 1u);\n"
    "    if (ho) { atomicAdd(st[9], 1u); col = vec3(1.0, 0.5, 0.0); } else col = vec3(0.25);\n"
    "  } else if (ha && ea < 0.005) { atomicAdd(st[3], 1u); col = vec3(0.1, 0.9, 0.1);\n"
    "  } else if (ha && ea < 0.02) { atomicAdd(st[4], 1u); col = vec3(0.5, 0.9, 0.1);\n"
    "  } else if (ho && eo < 0.02) { atomicAdd(st[5], 1u); col = vec3(0.1, 0.8, 0.8);\n"
    "  } else if (alpha_at(p0, dir, pg, tol)) { atomicAdd(st[10], 1u); col = vec3(0.1, 0.5, 0.6);\n"
    "  } else if (!ha) { atomicAdd(st[6], 1u); col = vec3(1.0, 0.0, 0.0);\n"
    "  } else if (length(dir * ta) < dg) { atomicAdd(st[7], 1u); col = vec3(1.0, 0.0, 1.0);\n"
    "  } else { atomicAdd(st[8], 1u); col = vec3(0.1, 0.2, 1.0); }\n"
    "  float shade = ha ? 0.45 + 0.55 * float((ia >> 8) & 255u) / 255.0 : 1.0;\n"
    "  int view = flip_y >> 8;\n"
    "  if (view == 1) { col = vec3(fract(log2(max(dg, 0.01))), sky ? 1.0 : 0.0, 0.0); shade = 1.0; }\n"
    "  if (view == 2) { col = vec3(fract(log2(max(length(dir * ta), 0.01))), ha ? 0.0 : 1.0, 0.0); shade = 1.0; }\n"
    "  imageStore(out_img, p, vec4(col * shade, 1.0));\n"
    "}\n";

// The sun shadow mask: for every pixel of the game's shadow pass, the point the depth buffer has there and a ray from
// it rays to the sun, spread over its disc. Pushed: the check's (size: the mask's), then vec4 sun (.w: the disc's half
// angle), ivec2 depth size, int all (1: every mesh casts; 0: only what has no alpha test; 2: as 0, and the rays that
// cross an alpha-tested mesh are counted in .b), int rays.
static const char *k_shadow_src =
    "#version 460\n"
    "#extension GL_EXT_ray_query : require\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform accelerationStructureEXT tlas;\n"
    "layout(set = 0, binding = 1) uniform sampler2D depth_tex;\n"
    "layout(set = 0, binding = 2, rgba16f) uniform writeonly image2D out_img;\n"
    "layout(push_constant, std430) uniform PC { float m[16]; ivec2 size; int flip_y; int depth01; float p22; float p23; vec4 sun;\n"
    "                                            ivec2 dsize; int all; int rays; float far_t; float cam_far; };\n"
    "vec3 point(vec2 n, float w) {\n"
    "  vec4 c = vec4(n * w, 0.0, w);\n"
    "  return vec3(dot(vec4(m[0], m[1], m[2], m[3]), c), dot(vec4(m[4], m[5], m[6], m[7]), c),\n"
    "              dot(vec4(m[8], m[9], m[10], m[11]), c)) + vec3(m[12], m[13], m[14]);\n"
    "}\n"
    "float clip_w(float z) { return p23 / (z + p22); }\n"
    "void main() {\n"
    "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
    "  if (any(greaterThanEqual(p, size))) return;\n"
    "  vec2 uv = (vec2(p) + 0.5) / vec2(size);\n"
    "  float d = texelFetch(depth_tex, min(ivec2(uv * vec2(dsize)), dsize - 1), 0).r;\n"
    "  if (d >= 0.9999999) { imageStore(out_img, p, vec4(1.0, 1.0, 0.0, 60000.0)); return; }\n"
    "  vec2 n = uv * 2.0 - 1.0;\n"
    "  if ((flip_y & 1) != 0) n.y = -n.y;\n"
    "  vec3 eye = vec3(m[12], m[13], m[14]);\n"
    "  vec3 pg = point(n, clip_w(d * 2.0 - 1.0));\n"
    "  float dist = length(pg - eye);\n"
    // (Video > Ray tracing distance: past cam_far from the eye no rays, and the game's own shadow: .r and .b 1 make
    //  rt_sh's answer the cascades'; over the last 15 % the two are mixed, so no line shows where one ends)
    "  float keep = cam_far > 0.0 ? 1.0 - smoothstep(0.85 * cam_far, cam_far, dist) : 1.0;\n"
    "  if (keep <= 0.0) { imageStore(out_img, p, vec4(1.0, 1.0, 1.0, min(clip_w(d * 2.0 - 1.0), 60000.0))); return; }\n"
    // (off the surface: towards the eye by what the depth buffer's steps are worth there, and a little up the light)
    "  vec3 o = pg + normalize(eye - pg) * (0.02 + 0.004 * dist) + sun.xyz * (0.02 + 0.002 * dist);\n"
    "  vec3 tx = normalize(cross(sun.xyz, abs(sun.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0))), ty = cross(sun.xyz, tx);\n"
    "  float rot = fract(52.9829189 * fract(0.06711056 * float(p.x) + 0.00583715 * float(p.y)));\n"  // (interleaved gradient noise)
    // (rays: the count, and above its low byte a step that goes up a frame: the pattern turns, and the filter's
    //  accumulation over the frames takes it out)
    "  int nr = rays & 255;\n"
    "  rot = fract(rot + float(rays >> 8) * 0.618034);\n"
    "  uint flags = gl_RayFlagsTerminateOnFirstHitEXT | (all == 1 ? gl_RayFlagsOpaqueEXT : all == 0 ? gl_RayFlagsCullNoOpaqueEXT : 0u);\n"
    // (the faces the game's shadow pass culls cast nothing, as in its own map. The pass looks from the light and a
    //  ray runs towards it, so the faces culled there, the instance's back faces, are the ray's front faces.)
    "  uint cf = (depth01 & 256) != 0 ? gl_RayFlagsCullFrontFacingTrianglesEXT : 0u;\n"
    "  flags |= cf;\n"
    "  float lit = 0.0, thru = 0.0;\n"
    "  float t0 = float((flip_y >> 8) & 0xFFF) * 0.01 + float(flip_y >> 20) * 0.001 * dist;\n"
    "  for (int i = 0; i < nr; i++) {\n"
    "    float a = 6.2831853 * (rot + float(i) * 0.618034), r = sun.w * sqrt((float(i) + 0.5) / float(nr));\n"
    "    vec3 dir = normalize(sun.xyz + (tx * cos(a) + ty * sin(a)) * r);\n"
    // (one ray from the surface on. What it meets before t0, where the rays used to start, is a caster too near to
    //  trust, such as the boots on the ground they stand on: the cascades, which hold every caster, decide there, so
    //  a character's shadow reaches its feet, #1240. Until 0.7.3 that was a second, short ray for every lit pixel.)
    "    rayQueryEXT q;\n"
    "    rayQueryInitializeEXT(q, tlas, flags, uint(depth01 & 255), o, all == 0 ? t0 : 0.0, dir, far_t);\n"
    "    bool cand = false, near = false, dark = false;\n"
    // (an alpha-tested triangle on the way: the ray ends there and the cascades decide)
    "    while (rayQueryProceedEXT(q)) {\n"
    "      if (rayQueryGetIntersectionTEXT(q, false) < t0) near = true;\n"
    "      else { cand = true; rayQueryTerminateEXT(q); }\n"
    "    }\n"
    "    if (!cand && rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionNoneEXT) {\n"
    "      dark = true;\n"
    "      if (rayQueryGetIntersectionTEXT(q, true) < t0) {\n"  // (the first hit ended it before t0: what is past it?)
    "        near = true;\n"
    "        rayQueryEXT q2;\n"
    "        rayQueryInitializeEXT(q2, tlas, flags, uint(depth01 & 255), o, t0, dir, far_t);\n"
    "        while (rayQueryProceedEXT(q2)) { cand = true; rayQueryTerminateEXT(q2); }\n"
    "        dark = !cand && rayQueryGetIntersectionTypeEXT(q2, true) != gl_RayQueryCommittedIntersectionNoneEXT;\n"
    "      }\n"
    "    }\n"
    "    if (!dark) { lit += 1.0; if (cand || near) thru += 1.0; }\n"
    "  }\n"
    // (with only the meshes without alpha test in the rays, mode 0, the near ones are looked for apart, as before)
    "  if (all == 0 && lit > thru) {\n"
    "    rayQueryEXT q;\n"
    "    rayQueryInitializeEXT(q, tlas, gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT | cf, uint(depth01 & 255), o, 0.0, sun.xyz, t0);\n"
    "    while (rayQueryProceedEXT(q)) {}\n"
    "    if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionNoneEXT) thru = lit;\n"
    "  }\n"
    "  vec2 lt = mix(vec2(1.0), vec2(lit, thru) / float(nr), keep);\n"
    "  imageStore(out_img, p, vec4(lt.x, 1.0, lt.y, min(clip_w(d * 2.0 - 1.0), 60000.0)));\n"
    "}\n";

// The mask filtered: 5x5, binomial, among the texels at about the same depth (the rays' few steps into a soft edge,
// without a near thing's shadow bleeding onto what is behind it)
static const char *k_blur_src =
    "#version 460\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 1) uniform sampler2D src;\n"
    "layout(set = 0, binding = 2, rgba16f) uniform writeonly image2D out_img;\n"
    "layout(set = 0, binding = 4) uniform sampler2D hist;\n"
    "layout(push_constant, std430) uniform PC { float m[16]; ivec2 size; int flip_y; int acc; float p22; float p23; float pm[16]; };\n"
    "void main() {\n"
    "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
    "  if (any(greaterThanEqual(p, size))) return;\n"
    "  vec4 c = texelFetch(src, p, 0);\n"
    "  const float g[3] = float[3](0.375, 0.25, 0.0625);\n"
    "  vec2 s = vec2(0.0), lo = c.rb, hi = c.rb;\n"
    "  float ws = 0.0;\n"
    "  for (int dy = -2; dy <= 2; dy++)\n"
    "    for (int dx = -2; dx <= 2; dx++) {\n"
    "      vec4 t = texelFetch(src, clamp(p + ivec2(dx, dy), ivec2(0), size - 1), 0);\n"
    "      float w = g[abs(dx)] * g[abs(dy)] * exp(-abs(t.a - c.a) / (0.03 * c.a + 0.05));\n"
    "      s += t.rb * w;\n"
    "      ws += w;\n"
    "      if (w > 0.001) { lo = min(lo, t.rb); hi = max(hi, t.rb); }\n"
    "    }\n"
    "  vec4 o = vec4(s.x / ws, c.g, s.y / ws, c.a);\n"
    // (over the frames: a fifth of this frame's on what this point of the surface had, found where it was on screen
    //  the frame before (pm) and taken only if what was there was as far from that eye as this point: the rays'
    //  pattern, which turns every frame, averages out; .a keeps the view depth for the next frame's test)
    "  if (acc != 0 && c.a < 59999.0) {\n"
    "    vec2 n = (vec2(p) + 0.5) / vec2(size) * 2.0 - 1.0;\n"
    "    if ((flip_y & 1) != 0) n.y = -n.y;\n"
    "    vec4 cw = vec4(n * c.a, 0.0, c.a);\n"
    "    vec4 h = vec4(vec3(dot(vec4(m[0], m[1], m[2], m[3]), cw), dot(vec4(m[4], m[5], m[6], m[7]), cw),\n"
    "                       dot(vec4(m[8], m[9], m[10], m[11]), cw)) + vec3(m[12], m[13], m[14]), 1.0);\n"
    "    float pw = dot(vec4(pm[12], pm[13], pm[14], pm[15]), h);\n"
    "    if (pw > 0.0) {\n"
    "      vec2 sxy = vec2(dot(vec4(pm[0], pm[1], pm[2], pm[3]), h), dot(vec4(pm[4], pm[5], pm[6], pm[7]), h)) / pw;\n"
    "      if ((flip_y & 1) != 0) sxy.y = -sxy.y;\n"
    "      vec2 huv = sxy * 0.5 + 0.5;\n"
    "      if (all(greaterThan(huv, vec2(0.0))) && all(lessThan(huv, vec2(1.0)))) {\n"
    "        vec4 hv = textureLod(hist, huv, 0.0);\n"
    // (the history held to what this frame's rays gave around the texel: where a shadow has just left, they all
    //  reached the sun and nothing of it stays, so a walking character's shadow has no trail; inside a penumbra
    //  they differ and the history keeps averaging)
    "        if (hv.g > 0.99 && abs(hv.a - pw) < 0.04 * pw + 0.1) o.rb = mix(clamp(hv.rb, lo, hi), o.rb, 0.2);\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  imageStore(out_img, p, o);\n"
    "}\n";

// Reflections: for every pixel, the view reflected in the G-buffer's normal there, and a ray along it against the
// scene's meshes. What it hits is looked for where it was on screen in the previous frame (pm: this frame's space to
// that frame's clip space) and takes the lit colour it had; .a is how far that can be trusted (0: no hit, or not on
// screen then; it fades towards the screen's edges). Pushed: the check's, then mode (debug | normals in view space <<
// 8) in place of depth01, and pm.
static const char *k_refl_src =
    "#version 460\n"
    "#extension GL_EXT_ray_query : require\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform accelerationStructureEXT tlas;\n"
    "layout(set = 0, binding = 1) uniform sampler2D depth_tex;\n"
    "layout(set = 0, binding = 2, rgba16f) uniform writeonly image2D out_img;\n"
    "layout(set = 0, binding = 3) uniform sampler2D normal_tex;\n"
    "layout(set = 0, binding = 4) uniform sampler2D prev_tex;\n"
    "layout(set = 0, binding = 5, rgba8) uniform writeonly image2D dbg_img;\n"
    "layout(set = 0, binding = 6) uniform sampler2D albedo_tex;\n"
    "layout(set = 0, binding = 7, rgba16f) uniform writeonly image2D add_img;\n"
    "layout(set = 0, binding = 8) uniform sampler2D hist_tex;\n"
    "layout(set = 0, binding = 9, std430) buffer CC { uint cc[]; };\n"
    "struct Lamp { vec4 pr; vec4 cs; };\n"
    "layout(set = 0, binding = 10, std430) readonly buffer LL { uvec4 ll_n; Lamp ll[]; };\n"
    "vec3 cc_dec(uint v) { vec3 c = vec3(float(v & 1023u), float((v >> 10) & 1023u), float((v >> 20) & 1023u)) / 1023.0; return c * c * 8.0; }\n"
    "uint cc_enc(vec3 c) { uvec3 u = uvec3(sqrt(clamp(c, vec3(0.0), vec3(8.0)) / 8.0) * 1023.0 + 0.5); return u.x | u.y << 10 | u.z << 20 | 1u << 30; }\n"
    "uint cc_sub(vec2 b) { return 1.0 - b.x - b.y > 0.5 ? 1u : b.x > 0.5 ? 2u : b.y > 0.5 ? 3u : 0u; }\n"
    "layout(push_constant, std430) uniform PC { float m[16]; ivec2 size; int flip_y; int mode; float p22; float p23; float pm[16]; float far_t; float cam_far; };\n"
    "vec3 point(vec2 n, float w) {\n"
    "  vec4 c = vec4(n * w, 0.0, w);\n"
    "  return vec3(dot(vec4(m[0], m[1], m[2], m[3]), c), dot(vec4(m[4], m[5], m[6], m[7]), c),\n"
    "              dot(vec4(m[8], m[9], m[10], m[11]), c)) + vec3(m[12], m[13], m[14]);\n"
    "}\n"
    "float clip_w(float z) { return p23 / (z + p22); }\n"
    // (the sources of the local lights the ray passes before it hits anything: a flame is drawn blended and is in no
    //  structure, so a fire, a torch or an open lamp had no reflection. Each is a soft ball of its light's colour, as
    //  wide as the source (a lamp inside its housing is behind the housing's hit and adds nothing). .a: how much of
    //  the ray it covers.)
    "vec4 lamps(vec3 o, vec3 R, float tmax) {\n"
    "  vec4 g = vec4(0.0);\n"
    "  for (uint i = 0u; i < min(ll_n.x, 64u); i++) {\n"
    "    vec3 d = ll[i].pr.xyz - o;\n"
    "    float s = dot(d, R);\n"
    "    if (s <= 0.0 || s >= tmax) continue;\n"
    "    float a = ll[i].cs.w;\n"
    "    float w = exp(-max(dot(d, d) - s * s, 0.0) / (a * a));\n"
    "    g += vec4(ll[i].cs.rgb * w, w);\n"
    "  }\n"
    "  return vec4(g.rgb, min(g.a, 1.0));\n"
    "}\n"
    // (one ray from o along R: what it hit, coloured from the frame before or the colour cache, premultiplied by how far
    //  that is trusted (.a, 0: nothing); stg and dbg for the testing views)
    "vec4 trace(vec3 o, vec3 R, bool level, inout int stg, inout vec3 dbg) {\n"
    "  rayQueryEXT q;\n"
    "  rayQueryInitializeEXT(q, tlas, gl_RayFlagsOpaqueEXT, 1u, o, 0.0, R, far_t);\n"
    "  while (rayQueryProceedEXT(q)) {}\n"
    "  if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {\n"
    "    if ((mode & 255) == 2) dbg = vec3(0.0, 0.0, 0.5);\n"
    "    return lamps(o, R, far_t);\n"
    "  }\n"
    "  float t = rayQueryGetIntersectionTEXT(q, true);\n"
    "  vec4 lg = lamps(o, R, t);\n"
    "  if ((mode & 255) == 2) dbg = vec3(fract(log2(max(t, 0.01))), 0.2, 0.2);\n"
    "  vec4 h = vec4(o + R * t, 1.0);\n"
    "  stg = t < 0.5 ? 7 : 4;\n"
    "  vec4 c = vec4(dot(vec4(pm[0], pm[1], pm[2], pm[3]), h), dot(vec4(pm[4], pm[5], pm[6], pm[7]), h),\n"
    "                dot(vec4(pm[8], pm[9], pm[10], pm[11]), h), dot(vec4(pm[12], pm[13], pm[14], pm[15]), h));\n"
    "  float k = 0.0;\n"
    "  vec3 sc = vec3(0.0);\n"
    "  if (c.w > 0.0) {\n"
    "    vec2 s = c.xy / c.w;\n"
    "    if ((flip_y & 1) != 0) s.y = -s.y;\n"
    "    vec2 e = smoothstep(vec2(1.0), vec2(0.9), abs(s));\n"
    "    k = e.x * e.y;\n"
    // (what the ray hit must be what is seen at that place of the screen: hidden behind something nearer, the
    //  colour there is that other thing's, which made far hillsides dark blotches on the water. The depth is this
    //  frame's, the place the frame before's: near enough. Something seen through the hit (a leaf card's gaps) passes.)
    "    float seen = clip_w(textureLod(depth_tex, s * 0.5 + 0.5, 0.0).r * 2.0 - 1.0);\n"
    "    if (((mode >> 27) & 1) == 0) k *= 1.0 - smoothstep(0.04, 0.10, (c.w - seen) / max(seen, 0.5) - 0.3 / max(seen, 0.5));\n"
    "    if (stg == 4) stg = 5;\n"
    "    if (k > 0.0) sc = textureLod(prev_tex, s * 0.5 + 0.5, 0.0).rgb;\n"
    "  }\n"
    // (not on screen, or hidden there: the colour its triangle had when it was last seen, the colour cache; the part of
    //  the triangle the ray hit, or the mean of its other parts that have one. Only for level surfaces, the water's
    //  mirror: elsewhere the surface's own reflection is a blur of the game's cube, and what a cell's flat colour adds
    //  there would be kept in the cache again, frame after frame.)
    "  vec4 cch = vec4(0.0);\n"
    "  if (((mode >> 28) & 1) != 0 && k < 1.0 && level) {\n"
    "    uint ti = (uint(rayQueryGetIntersectionInstanceCustomIndexEXT(q, true)) + uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, true))) * 4u;\n"
    "    if (ti + 3u < uint(cc.length())) {\n"
    "      uint v = cc[ti + cc_sub(rayQueryGetIntersectionBarycentricsEXT(q, true))];\n"
    "      if ((v >> 30) != 0u) cch = vec4(cc_dec(v), 1.0);\n"
    "      else {\n"
    "        for (uint i = 0u; i < 4u; i++) { v = cc[ti + i]; if ((v >> 30) != 0u) cch += vec4(cc_dec(v), 1.0); }\n"
    "        if (cch.a > 0.0) cch /= cch.a;\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  if ((mode & 255) == 9) k = 0.0;\n"  // (9, testing: the cache alone)
    // (and within reach; premultiplied, for the readers' filter)
    "  float a = (k + (1.0 - k) * cch.a) * (1.0 - smoothstep(1500.0, 3000.0, t));\n"
    "  if (a <= 0.0) return lg;\n"
    "  if (stg == 5 || k < 1.0) stg = 6;\n"
    "  return vec4(mix(cch.rgb, sc, k) * a * (1.0 - lg.a) + lg.rgb, max(a, lg.a));\n"
    "}\n"
    "void main() {\n"
    "  ivec2 p = ivec2(gl_GlobalInvocationID.xy), hp = p;\n"
    "  if (((mode >> 31) & 1) != 0) { imageStore(out_img, hp, vec4(0.0)); imageStore(add_img, hp, vec4(0.0)); return; }\n"  // (bit 31: off, the indirect light alone)
    // (Video > Ray tracing resolution, mode's bit 19: Full, a ray a pixel every frame; Half, a ray every other pixel
    //  each way, the reflection at half the scene's size, and which of the 2x2 a frame: over four frames every pixel
    //  has had its ray)
    "  if (((mode >> 19) & 1) != 0) { if (any(greaterThanEqual(p, size))) return; }\n"
    "  else {\n"
    "    if (any(greaterThanEqual(hp * 2, size))) return;\n"
    "    p = min(hp * 2 + ivec2((mode >> 24) & 1, (mode >> 25) & 1), size - 1);\n"
    "  }\n"
    "  vec2 huv = vec2(-2.0);\n"
    "  int stg = 0;\n"
    "  bool level = false;\n"
    "  vec3 dbgN = vec3(0.0), dbgV = vec3(0.0);\n"
    "  float d = texelFetch(depth_tex, p, 0).r;\n"
    "  vec4 res = vec4(0.0);\n"
    "  vec3 dbg = vec3(0.0);\n"
    // (the gloss: the albedo's alpha, its top 3 bits, 0..7; the game's specular exponent is 2 to that less 2)
    "  float gl = ((mode >> 16) & 1) != 0 ? float((uint(texelFetch(albedo_tex, p, 0).a * 255.0 + 0.5) >> 5) & 7u) : 0.0;\n"
    // (the normals target's alpha: on characters, the specular mask: metal and hair bright, cloth and skin dark)
    "  float sm = texelFetch(normal_tex, p, 0).a;\n"
    "  if (d < 0.9999999) {\n"
    "    vec2 n = (vec2(p) + 0.5) / vec2(size) * 2.0 - 1.0;\n"
    "    if ((flip_y & 1) != 0) n.y = -n.y;\n"
    "    vec3 eye = vec3(m[12], m[13], m[14]);\n"
    "    vec3 pg = point(n, clip_w(d * 2.0 - 1.0));\n"
    "    {\n"  // (where this surface point was on screen in the frame before: its reflection's history)
    "      vec4 h = vec4(pg, 1.0);\n"
    "      vec4 c = vec4(dot(vec4(pm[0], pm[1], pm[2], pm[3]), h), dot(vec4(pm[4], pm[5], pm[6], pm[7]), h), 0.0,\n"
    "                    dot(vec4(pm[12], pm[13], pm[14], pm[15]), h));\n"
    "      if (c.w > 0.0) { vec2 s = c.xy / c.w; if ((flip_y & 1) != 0) s.y = -s.y; huv = s * 0.5 + 0.5; }\n"
    "    }\n"
    "    float dist = length(pg - eye);\n"
    // (Video > Ray tracing distance: past cam_far from the eye no rays and the game's own reflection; over the last
    //  15 % the traced one fades out)
    "    float keep = cam_far > 0.0 ? 1.0 - smoothstep(0.85 * cam_far, cam_far, dist) : 1.0;\n"
    "    vec3 V = (pg - eye) / dist;\n"
    "    vec3 N = texelFetch(normal_tex, p, 0).xyz * 2.0 - 1.0;\n"
    "    if (((mode >> 8) & 1) != 0) {\n"  // (view space: the view's axes in this frame's, from the capture matrix)
    // (right: clip x's column; forward: clip w's; up from the two, right x forward, so the image's way up does not
    //  matter: checked on a lake, whose normal must come out straight up; the normals' z points back at the eye)
    "      vec3 X = normalize(vec3(m[0], m[4], m[8])), F = normalize(vec3(m[3], m[7], m[11]));\n"
    "      X = normalize(X - F * dot(X, F));\n"
    "      N = X * N.x + cross(X, F) * N.y - F * N.z;\n"
    "    }\n"
    "    if (((mode >> 9) & 1) != 0) N = vec3(0.0, 1.0, 0.0);\n"  // (testing, SAVAGEWIND_RT_NORMAL_VIEW=2: straight up)
    "    dbg = (mode & 255) == 3 ? vec3(texelFetch(normal_tex, p, 0).a) : N * 0.5 + 0.5;\n"
    "    dbgN = N; dbgV = V;\n"
    "    stg = 1;\n"
    "    if (dot(N, N) > 0.25) {\n"
    "      stg = 2;\n"
    "      N = normalize(N);\n"
    // (a surface that is all but level: the water. Its ripples are a normal map a few degrees deep, and a ray along
    //  each scattered the reflection into streaks; most of the way to straight up, still water is a mirror and the
    //  ripples still show. mode's bits 10..15: how far, in 64ths)
    "      level = N.y > 0.94;\n"
    "      if (level) N = normalize(mix(N, vec3(0.0, 1.0, 0.0), float((mode >> 10) & 63) / 64.0));\n"
    "      vec3 R = reflect(V, N);\n"
    // (a ray only where something takes the traced colour sharply: the water, a gloss of 3 and over (what the opaque
    //  reflections add starts above 3.5) and the characters' metal by their mask. The rest, ground, rock, grass, bark,
    //  keeps the game's own reflection: its blurred lookups took next to nothing of the traced one, in clear weather
    //  and in rain, and its rays were 1.8 ms of the pass's 7.8 at 1440p on an RTX 3060)
    "      if (dot(R, N) > 0.0 && keep > 0.0 && (level || gl >= 2.5 || sm > 0.55)) {\n"
    "        vec3 o = pg + N * (0.03 + 0.003 * dist);\n"
    // (a level surface: the water is in the structure too, since the draws after the flush are, and in layers a few
    //  centimetres apart; the ray leaves from above them all. mode's bits 29..30: 0 12 cm, 1 none, 2 30 cm)
    "        if (level) o.y += ((mode >> 29) & 3) == 1 ? 0.0 : ((mode >> 29) & 3) == 2 ? 0.3 : 0.12;\n"
    "        stg = 3;\n"
    // (Video > Ray tracing samples, mode's bits 17..18: rays a pixel, spread over the surface's own reflection lobe:
    //  the game's specular exponent from the gloss, e = 2^(gl-2), whose lobe is down to half at cos = 0.5^(1/(e+1));
    //  on the characters (gloss 2 all over) by their specular mask. Level surfaces, the water, are a mirror, and rough
    //  ones (gloss up to 4, a lobe 0.45 wide or more: the ground, rock, grass, whose blurred lookups take little of the
    //  traced colour): one ray.
    //  The pattern turns a frame (bits 20..22) and the accumulation over the frames averages it.)
    "        float cone = 0.0;\n"
    "        if (!level && ((mode >> 16) & 1) != 0) {\n"
    "          cone = min(acos(pow(0.5, 1.0 / (exp2(gl - 2.0) + 1.0))), 0.5);\n"
    "          if (abs(gl - 2.0) < 0.5 && sm > 0.55) cone = mix(0.15, 0.03, smoothstep(0.55, 0.9, sm));\n"
    "        }\n"
    "        int ns = cone > 0.0 && cone < 0.45 ? 1 << ((mode >> 17) & 3) : 1;\n"
    "        vec3 tx = normalize(cross(R, abs(R.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0))), ty = cross(R, tx);\n"
    "        float rot = fract(52.9829189 * fract(0.06711056 * float(p.x) + 0.00583715 * float(p.y)) + float((mode >> 20) & 7) * 0.618034);\n"
    "        vec4 acc = vec4(0.0);\n"
    "        for (int i = 0; i < ns; i++) {\n"
    "          vec3 Ri = R;\n"
    "          if (cone > 0.0) {\n"
    "            float an = 6.2831853 * (rot + float(i) * 0.618034), r = tan(cone) * sqrt((float(i) + 0.5) / float(ns));\n"
    "            Ri = normalize(R + (tx * cos(an) + ty * sin(an)) * r);\n"
    "            if (dot(Ri, N) <= 0.0) Ri = R;\n"
    "          }\n"
    "          int si = 3;\n"
    "          vec3 di = dbg;\n"
    "          acc += trace(o, Ri, level, si, di);\n"
    "          if (i == 0) { stg = si; dbg = di; }\n"
    "        }\n"
    "        res = acc / float(ns) * keep;\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  if ((mode & 255) == 4) dbg = vec3(gl / 7.0);\n"
    "  if ((mode & 255) == 5) dbg = vec3(float(uint(texelFetch(albedo_tex, p, 0).a * 255.0 + 0.5) & 31u) / 31.0);\n"
    // (accumulated: a fifth of this frame's over what the surface had; none where it was off screen)
    "  if (((mode >> 26) & 1) != 0 && all(greaterThan(huv, vec2(0.0))) && all(lessThan(huv, vec2(1.0))))\n"
    "    res = mix(textureLod(hist_tex, huv, 0.0), res, 0.2);\n"
    // (6, testing: green no depth, red no normal, yellow a reflection into the surface, blue no hit, cyan a hit behind
    //  the eye of the frame before, white a hit not trusted, black a hit at once; a trusted hit keeps its colour)
    "  if ((mode & 255) == 6 && stg != 6)\n"
    "    res = vec4(stg == 0 ? vec3(0.0, 1.0, 0.0) : stg == 1 ? vec3(1.0, 0.0, 0.0) : stg == 2 ? vec3(1.0, 1.0, 0.0) : stg == 3 ? vec3(0.0, 0.0, 1.0) :\n"
    "               stg == 4 ? vec3(0.0, 1.0, 1.0) : stg == 5 ? vec3(1.0) : vec3(0.02), 1.0);\n"
    "  if ((mode & 255) == 7) res = vec4(dbgN * 0.5 + 0.5, 1.0);\n"  // (7, 8, testing: the normal used, the view direction)
    "  if ((mode & 255) == 8) res = vec4(dbgV * 0.5 + 0.5, 1.0);\n"
    "  imageStore(out_img, hp, res);\n"
    "  imageStore(add_img, hp, ((mode >> 23) & 1) != 0 ? vec4(0.0) : vec4(res.rgb * smoothstep(3.5, 6.5, gl), smoothstep(0.55, 0.9, sm)));\n"
    "  if ((mode & 255) != 0) imageStore(dbg_img, p, vec4(dbg, 1.0));\n"
    "}\n";
// (mode's bit 23: Reflections on opaque surfaces turned off since the start: what they add is 0. Turning them on needs
//  the composition passes translated with them, at the next start.)

// The colour cache's fill (CC_K above): a ray through every other pixel each way (the reflections' pixel of the frame);
// where it hits what the depth buffer has there, that triangle's cell takes the lit colour the point had in the frame
// before (pm), mixed into what it held. Bound and pushed as the reflections'.
static const char *k_fill_src =
    "#version 460\n"
    "#extension GL_EXT_ray_query : require\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform accelerationStructureEXT tlas;\n"
    "layout(set = 0, binding = 1) uniform sampler2D depth_tex;\n"
    "layout(set = 0, binding = 4) uniform sampler2D prev_tex;\n"
    "layout(set = 0, binding = 9, std430) buffer CC { uint cc[]; };\n"
    "vec3 cc_dec(uint v) { vec3 c = vec3(float(v & 1023u), float((v >> 10) & 1023u), float((v >> 20) & 1023u)) / 1023.0; return c * c * 8.0; }\n"
    "uint cc_enc(vec3 c) { uvec3 u = uvec3(sqrt(clamp(c, vec3(0.0), vec3(8.0)) / 8.0) * 1023.0 + 0.5); return u.x | u.y << 10 | u.z << 20 | 1u << 30; }\n"
    "uint cc_sub(vec2 b) { return 1.0 - b.x - b.y > 0.5 ? 1u : b.x > 0.5 ? 2u : b.y > 0.5 ? 3u : 0u; }\n"
    "layout(push_constant, std430) uniform PC { float m[16]; ivec2 size; int flip_y; int mode; float p22; float p23; float pm[16]; float far_t; float cam_far; };\n"
    "vec3 point(vec2 n, float w) {\n"
    "  vec4 c = vec4(n * w, 0.0, w);\n"
    "  return vec3(dot(vec4(m[0], m[1], m[2], m[3]), c), dot(vec4(m[4], m[5], m[6], m[7]), c),\n"
    "              dot(vec4(m[8], m[9], m[10], m[11]), c)) + vec3(m[12], m[13], m[14]);\n"
    "}\n"
    "float clip_w(float z) { return p23 / (z + p22); }\n"
    "void main() {\n"
    "  ivec2 hp = ivec2(gl_GlobalInvocationID.xy);\n"
    "  if (any(greaterThanEqual(hp * 2, size))) return;\n"
    "  ivec2 p = min(hp * 2 + ivec2((mode >> 24) & 1, (mode >> 25) & 1), size - 1);\n"
    "  float d = texelFetch(depth_tex, p, 0).r;\n"
    "  if (d >= 0.9999999) return;\n"
    "  vec2 n = (vec2(p) + 0.5) / vec2(size) * 2.0 - 1.0;\n"
    "  if ((flip_y & 1) != 0) n.y = -n.y;\n"
    "  vec3 p0 = point(n, clip_w(-1.0)), p1 = point(n, clip_w(1.0)), pg = point(n, clip_w(d * 2.0 - 1.0));\n"
    "  vec3 dir = p1 - p0;\n"
    // (only the stretch of the ray by the point the depth buffer has: the triangle wanted is there or nowhere, and a
    //  ray across the whole scene for every pixel was 2 ms of a 16 ms frame at 1440p on an RTX 3060)
    "  float tg = length(pg - p0) / length(dir), tw = max(0.012 * tg, 0.004 / length(dir));\n"
    "  rayQueryEXT q;\n"
    "  rayQueryInitializeEXT(q, tlas, gl_RayFlagsOpaqueEXT | gl_RayFlagsCullBackFacingTrianglesEXT, 1u, p0, max(tg - tw, 0.0), dir, min(tg + tw, 1.0));\n"
    "  while (rayQueryProceedEXT(q)) {}\n"
    "  if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT) return;\n"
    "  float t = rayQueryGetIntersectionTEXT(q, true);\n"
    // (the triangle the pixel shows: not a leaf card's gap, nor something the depth buffer has and the structure not)
    "  if (length(p0 + dir * t - pg) / max(length(pg - p0), 0.25) > 0.01) return;\n"
    "  vec4 h = vec4(pg, 1.0);\n"
    "  vec3 c = vec3(dot(vec4(pm[0], pm[1], pm[2], pm[3]), h), dot(vec4(pm[4], pm[5], pm[6], pm[7]), h), dot(vec4(pm[12], pm[13], pm[14], pm[15]), h));\n"
    "  if (c.z <= 0.0) return;\n"
    "  vec2 s = c.xy / c.z;\n"
    "  if ((flip_y & 1) != 0) s.y = -s.y;\n"
    "  if (any(greaterThan(abs(s), vec2(0.98)))) return;\n"
    "  vec3 col = textureLod(prev_tex, s * 0.5 + 0.5, 0.0).rgb;\n"
    "  uint i = (uint(rayQueryGetIntersectionInstanceCustomIndexEXT(q, true)) + uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, true))) * 4u +\n"
    "           cc_sub(rayQueryGetIntersectionBarycentricsEXT(q, true));\n"
    "  if (i >= uint(cc.length())) return;\n"
    "  uint o = cc[i];\n"
    "  if ((o >> 30) != 0u) col = mix(cc_dec(o), col, 0.3);\n"
    "  cc[i] = cc_enc(col);\n"
    "}\n";

// Indirect light: for every other pixel each way (the reflections' pixel of the frame), rays over the hemisphere of the
// G-buffer's normal, as many as the cosine weighs each way; what one hits within GI_RANGE takes its lit colour from the
// frame before (where it was on screen and seen) or the colour cache. Their mean is the light those surfaces send back:
// times the albedo and GI_STRENGTH it is what the composition passes add. Accumulated over the frames as the
// reflections are. Bound and pushed as the reflections' (out: binding 2, history: 8).
static const char *k_gi_src =
    "#version 460\n"
    "#extension GL_EXT_ray_query : require\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform accelerationStructureEXT tlas;\n"
    "layout(set = 0, binding = 1) uniform sampler2D depth_tex;\n"
    "layout(set = 0, binding = 2, rgba16f) uniform writeonly image2D out_img;\n"
    "layout(set = 0, binding = 3) uniform sampler2D normal_tex;\n"
    "layout(set = 0, binding = 4) uniform sampler2D prev_tex;\n"
    "layout(set = 0, binding = 5, rgba8) uniform writeonly image2D dbg_img;\n"
    "layout(set = 0, binding = 6) uniform sampler2D albedo_tex;\n"
    "layout(set = 0, binding = 8) uniform sampler2D hist_tex;\n"
    "layout(set = 0, binding = 9, std430) buffer CC { uint cc[]; };\n"
    "layout(constant_id = 0) const float GI_STRENGTH = 0.35;\n"
    "layout(constant_id = 1) const float GI_RANGE = 25.0;\n"
    "layout(constant_id = 2) const float GI_SHADE_LO = 2.0;\n"
    "layout(constant_id = 3) const float GI_SHADE_HI = 5.0;\n"
    "layout(constant_id = 4) const float AO_STRENGTH = 0.0;\n"
    "layout(constant_id = 5) const float AO_RANGE = 1.5;\n"
    "layout(constant_id = 6) const float AO_SUN = 0.5;\n"
    "vec3 cc_dec(uint v) { vec3 c = vec3(float(v & 1023u), float((v >> 10) & 1023u), float((v >> 20) & 1023u)) / 1023.0; return c * c * 8.0; }\n"
    "uint cc_sub(vec2 b) { return 1.0 - b.x - b.y > 0.5 ? 1u : b.x > 0.5 ? 2u : b.y > 0.5 ? 3u : 0u; }\n"
    "layout(push_constant, std430) uniform PC { float m[16]; ivec2 size; int flip_y; int mode; float p22; float p23; float pm[16]; float far_t; float cam_far; };\n"
    "vec3 point(vec2 n, float w) {\n"
    "  vec4 c = vec4(n * w, 0.0, w);\n"
    "  return vec3(dot(vec4(m[0], m[1], m[2], m[3]), c), dot(vec4(m[4], m[5], m[6], m[7]), c),\n"
    "              dot(vec4(m[8], m[9], m[10], m[11]), c)) + vec3(m[12], m[13], m[14]);\n"
    "}\n"
    "float clip_w(float z) { return p23 / (z + p22); }\n"
    "void main() {\n"
    "  ivec2 hp = ivec2(gl_GlobalInvocationID.xy);\n"
    "  if (any(greaterThanEqual(hp * 2, size))) return;\n"
    // (bit 19: the light turned off since the start; the ambient occlusion, AO_STRENGTH, may still be wanted)
    "  float aos = ((mode >> 23) & 1) != 0 ? 0.0 : AO_STRENGTH;\n"
    "  bool light = ((mode >> 19) & 1) == 0;\n"
    "  if (!light && aos <= 0.0) { imageStore(out_img, hp, vec4(0.0)); return; }\n"
    "  ivec2 p = min(hp * 2 + ivec2((mode >> 24) & 1, (mode >> 25) & 1), size - 1);\n"
    "  float d = texelFetch(depth_tex, p, 0).r;\n"
    "  vec4 res = vec4(0.0);\n"
    "  vec2 huv = vec2(-2.0);\n"
    "  vec3 dbg = vec3(0.0);\n"
    "  if (d < 0.9999999 && ((mode >> 16) & 1) != 0) {\n"
    "    vec2 n = (vec2(p) + 0.5) / vec2(size) * 2.0 - 1.0;\n"
    "    if ((flip_y & 1) != 0) n.y = -n.y;\n"
    "    vec3 eye = vec3(m[12], m[13], m[14]);\n"
    "    vec3 pg = point(n, clip_w(d * 2.0 - 1.0));\n"
    "    {\n"
    "      vec4 h = vec4(pg, 1.0);\n"
    "      vec4 c = vec4(dot(vec4(pm[0], pm[1], pm[2], pm[3]), h), dot(vec4(pm[4], pm[5], pm[6], pm[7]), h), 0.0,\n"
    "                    dot(vec4(pm[12], pm[13], pm[14], pm[15]), h));\n"
    "      if (c.w > 0.0) { vec2 s = c.xy / c.w; if ((flip_y & 1) != 0) s.y = -s.y; huv = s * 0.5 + 0.5; }\n"
    "    }\n"
    "    float dist = length(pg - eye);\n"
    "    float keep = cam_far > 0.0 ? 1.0 - smoothstep(0.85 * cam_far, cam_far, dist) : 1.0;\n"
    "    vec3 N = texelFetch(normal_tex, p, 0).xyz * 2.0 - 1.0;\n"
    "    if (((mode >> 8) & 1) != 0) {\n"
    "      vec3 X = normalize(vec3(m[0], m[4], m[8])), F = normalize(vec3(m[3], m[7], m[11]));\n"
    "      X = normalize(X - F * dot(X, F));\n"
    "      N = X * N.x + cross(X, F) * N.y - F * N.z;\n"
    "    }\n"
    "    if (dot(N, N) > 0.25 && keep > 0.0) {\n"
    "      N = normalize(N);\n"
    "      vec3 o = pg + N * (0.05 + 0.004 * dist);\n"
    "      vec3 tx = normalize(cross(N, abs(N.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0))), ty = cross(N, tx);\n"
    // (two numbers a pixel that turn every frame (bits 20..22): where on the disc each ray goes)
    "      float f = float((mode >> 20) & 7);\n"
    "      vec2 xi0 = fract(vec2(52.9829189 * fract(0.06711056 * float(p.x) + 0.00583715 * float(p.y)),\n"
    "                            52.9829189 * fract(0.00583715 * float(p.x) + 0.06711056 * float(p.y))) + f * vec2(0.618034, 0.754878));\n"
    // (Video > Ray tracing samples, bits 17..18: 1 ray a frame, 2 from 4 samples; the accumulation over about ten
    //  frames does the rest: 4 a frame cost 4.5 ms at 1440p on an RTX 3060)
    "      int ns = ((mode >> 17) & 3) >= 2 ? 2 : 1;\n"
    "      vec3 sum = vec3(0.0);\n"
    "      float occ = 0.0;\n"
    "      vec3 alb = texelFetch(albedo_tex, p, 0).rgb;\n"
    // (in the shade only: a surface the sun lights already has the game's light many times the bounce, and adding it
    //  there washed the sunlit rock out. How lit the point was the frame before: its lit colour over its albedo, the
    //  light it took; from GI_SHADE_LO of it all the bounce, from GI_SHADE_HI none)
    "      float w = 1.0, shade = 1.0;\n"
    "      if (all(greaterThan(huv, vec2(0.0))) && all(lessThan(huv, vec2(1.0)))) {\n"
    "        const vec3 Y = vec3(0.2126, 0.7152, 0.0722);\n"
    "        float lit = dot(textureLod(prev_tex, huv, 0.0).rgb, Y) / max(dot(alb, Y), 0.04);\n"
    "        w = 1.0 - smoothstep(GI_SHADE_LO, GI_SHADE_HI, lit);\n"
    "        shade = w;\n"
    "        if ((mode & 255) == 11) dbg = vec3(lit / 32.0, w, 0.0);\n"
    "      }\n"
    "      if (!light) w = 0.0;\n"
    // (and where it takes none of it, no ray: by day most of the screen, 0.7.3; with the ambient occlusion on, a short
    //  one there, for the occlusion alone)
    "      bool far = w > 0.0;\n"
    "      for (int i = 0; i < (far || aos > 0.0 ? ns : 0); i++) {\n"
    "        vec2 xi = fract(xi0 + float(i) * vec2(0.754878, 0.569840));\n"
    "        float r = sqrt(xi.x), ph = 6.2831853 * xi.y;\n"
    "        vec3 dir = normalize(tx * (r * cos(ph)) + ty * (r * sin(ph)) + N * sqrt(max(1.0 - xi.x, 0.0)));\n"
    "        rayQueryEXT q;\n"
    // (with the ambient occlusion, not the ground cover: sheets metres wide with grass painted on them, which stay in the
    //  structure whole where the game has faded them out, near the camera. The rays take every mesh as solid, and the
    //  ground under those sheets had dark patches with straight edges, #1956)
    "        rayQueryInitializeEXT(q, tlas, gl_RayFlagsOpaqueEXT, aos > 0.0 ? 32u : 1u, o, 0.0, dir, far ? GI_RANGE : AO_RANGE);\n"
    "        while (rayQueryProceedEXT(q)) {}\n"
    "        if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT) continue;\n"
    "        float t = rayQueryGetIntersectionTEXT(q, true);\n"
    // (the ambient occlusion: how near the ray was stopped, all of it up to a third of AO_RANGE, none from AO_RANGE)
    "        occ += 1.0 - smoothstep(0.33 * AO_RANGE, AO_RANGE, t);\n"
    "        if (!far) continue;\n"
    "        vec4 h = vec4(o + dir * t, 1.0);\n"
    "        vec4 c = vec4(dot(vec4(pm[0], pm[1], pm[2], pm[3]), h), dot(vec4(pm[4], pm[5], pm[6], pm[7]), h), 0.0,\n"
    "                      dot(vec4(pm[12], pm[13], pm[14], pm[15]), h));\n"
    "        float k = 0.0;\n"
    "        vec3 L = vec3(0.0);\n"
    "        if (c.w > 0.0) {\n"
    "          vec2 s = c.xy / c.w;\n"
    "          if ((flip_y & 1) != 0) s.y = -s.y;\n"
    "          vec2 e = smoothstep(vec2(1.0), vec2(0.9), abs(s));\n"
    "          k = e.x * e.y;\n"
    "          float seen = clip_w(textureLod(depth_tex, s * 0.5 + 0.5, 0.0).r * 2.0 - 1.0);\n"
    "          k *= 1.0 - smoothstep(0.04, 0.10, (c.w - seen) / max(seen, 0.5) - 0.3 / max(seen, 0.5));\n"
    "          if (k > 0.0) L = textureLod(prev_tex, s * 0.5 + 0.5, 0.0).rgb;\n"
    "        }\n"
    // (not on screen: the colour cache, if it has the triangle: the part of it the ray hit, or the mean of its other
    //  parts that have a colour, as the reflections do. Measured: 1 to 6 % of the hits had only those.)
    "        if (k < 1.0 && ((mode >> 28) & 1) != 0) {\n"
    "          uint ti = (uint(rayQueryGetIntersectionInstanceCustomIndexEXT(q, true)) + uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, true))) * 4u;\n"
    "          if (ti + 3u < uint(cc.length())) {\n"
    "            uint v = cc[ti + cc_sub(rayQueryGetIntersectionBarycentricsEXT(q, true))];\n"
    "            vec4 ch = vec4(0.0);\n"
    "            if ((v >> 30) != 0u) ch = vec4(cc_dec(v), 1.0);\n"
    "            else {\n"
    "              for (uint ci = 0u; ci < 4u; ci++) { v = cc[ti + ci]; if ((v >> 30) != 0u) ch += vec4(cc_dec(v), 1.0); }\n"
    "              if (ch.a > 0.0) ch /= ch.a;\n"
    "            }\n"
    "            if (ch.a > 0.0) { L = mix(ch.rgb, L, k); k = 1.0; }\n"
    "          }\n"
    "        }\n"
    "        sum += L * k * (1.0 - smoothstep(0.6 * GI_RANGE, GI_RANGE, t));\n"
    "      }\n"
    // (.a: the share of the pass's light the ambient occlusion takes away; less of it where the sun lights the point)
    "      res = vec4(alb * sum / float(ns) * GI_STRENGTH * keep * w, occ / float(ns) * aos * keep * mix(AO_SUN, 1.0, shade));\n"
    "    }\n"
    "  }\n"
    // (accumulated: a tenth of this frame's over what the surface had; none where it was off screen)
    "  if (((mode >> 26) & 1) != 0 && all(greaterThan(huv, vec2(0.0))) && all(lessThan(huv, vec2(1.0))))\n"
    "    res = mix(textureLod(hist_tex, huv, 0.0), res, 0.1);\n"
    "  imageStore(out_img, hp, res);\n"
    // (testing, SAVAGEWIND_RT_REFL_DEBUG to the check's image: 10 what is added, four times; 11 how lit a point is (red,
    //  a 32nd) and the share of the bounce it takes (green))
    "  if ((mode & 255) == 10) dbg = res.rgb * 4.0;\n"
    "  if ((mode & 255) == 10 || (mode & 255) == 11) imageStore(dbg_img, p, vec4(dbg, 1.0));\n"
    "}\n";

#define CAP_USAGE (VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR)
static void init(void) {
    if (inited) return;
    inited = true;
    if (glass_wanted()) rt_glass_start();
    geos = malloc(sizeof *geos * MAX_GEO);
    buf_make(&cap, (uint64_t)vcap * 16, CAP_USAGE, false);
    for (int i = 0; i < NIDX; i++)
        buf_make(&idx[i], (uint64_t)ICAP * 4, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true);
    buf_make(&inst_buf, sizeof(VkAccelerationStructureInstanceKHR), VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true);
    if (mode) {
        meshes = calloc(MESH_CAP, sizeof *meshes);
        ords = calloc(MESH_CAP, sizeof *ords);
        buf_make(&pidx, (uint64_t)PIDX_CAP * 4, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true);
        {   // (how far it may grow: an eighth of the largest video memory heap, at most 1.5 GB. It starts at a sixteenth,
            //  at least AS_ARENA: growing empties it, a frame of full builds and a few with the game's own shadows, and
            //  open areas held 470 MB on an RTX 5070 Ti, more on AMD; a 16 GB card starts at 1 GB, an 8 GB one at 512 MB)
            VkPhysicalDeviceMemoryProperties mp;
            vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
            uint64_t heap = 0;
            for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
                if ((mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[i].size > heap) heap = mp.memoryHeaps[i].size;
            as_cap_max = heap / 8 < (1536ull << 20) ? heap / 8 : (1536ull << 20);
            if (as_cap_max < AS_ARENA) as_cap_max = AS_ARENA;
            uint64_t first = (heap / 16) & ~((1ull << 20) - 1);
            if (first < AS_ARENA) first = AS_ARENA;
            if (first > as_cap_max) first = as_cap_max;
            if (!buf_try_make(&as_arena, first, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false))
                buf_make(&as_arena, first = AS_ARENA, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false);
            LOG("[rt] mesh structures: %llu MB (may grow to %llu MB)\n", (unsigned long long)(first >> 20),
                (unsigned long long)(as_cap_max >> 20));
        }
        buf_make(&scratch, SCRATCH_M, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
        for (int i = 0; i < NIDX; i++)
            buf_make(&inst_ring[i], (uint64_t)MAX_GEO * sizeof(VkAccelerationStructureInstanceKHR),
                     VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true);
    }
    buf_make(&stats, 64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
    buf_make(&stats_host, 64 * NRES, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    VkDescriptorSetLayoutBinding lb[5] = {
        {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};  // (the shadow filter's history)
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 5, .pBindings = lb};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &dlayout));
    VkDescriptorPoolSize ps_[4] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 8 * NRES}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 29 * NRES},
                                   {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 16 * NRES}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 13 * NRES}};
    VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8 * NRES, .poolSizeCount = 4, .pPoolSizes = ps_};
    VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &pi, NULL, &dpool));
    for (int i = 0; i < NRES; i++) {
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool,
                                          .descriptorSetCount = 1, .pSetLayouts = &dlayout};
        VK_CHECK(vkAllocateDescriptorSets(g_vk.dev, &ai, &dsets[i]));
    }
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 152};
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dlayout,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &pl, NULL, &playout));
    VkShaderModule m = vk_compile_glsl(k_check_src, STAGE_COMPUTE, "rt_check");
    if (!m) FATAL("[rt] the check shader did not compile\n");
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = playout,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"}};
    VK_CHECK(vk_create_compute_pipelines(VK_NULL_HANDLE, 1, &ci, &pipe));
    if (rtr_local_shadows()) {
        VkShaderModule om = vk_compile_glsl(k_own_src, STAGE_COMPUTE, "rt_own");
        if (!om) FATAL("[rt] the lamps' housing shader did not compile\n");
        VkComputePipelineCreateInfo oci = ci;
        oci.stage.module = om;
        VK_CHECK(vk_create_compute_pipelines(VK_NULL_HANDLE, 1, &oci, &own_pipe));
        buf_make(&own_buf, (uint64_t)NRES * OWN_ROOM, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        memset(own_buf.ptr, 0, own_buf.size);
        for (int i = 0; i < NRES; i++) {
            VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool,
                                              .descriptorSetCount = 1, .pSetLayouts = &dlayout};
            VK_CHECK(vkAllocateDescriptorSets(g_vk.dev, &ai, &own_sets[i]));
        }
    }
    if (rtr_shadows()) {
        VkShaderModule sm = vk_compile_glsl(k_shadow_src, STAGE_COMPUTE, "rt_shadow");
        if (!sm) FATAL("[rt] the shadow shader did not compile\n");
        ci.stage.module = sm;
        VK_CHECK(vk_create_compute_pipelines(VK_NULL_HANDLE, 1, &ci, &shadow_pipe));
        VkShaderModule bm = vk_compile_glsl(k_blur_src, STAGE_COMPUTE, "rt_blur");
        if (!bm) FATAL("[rt] the shadow filter did not compile\n");
        ci.stage.module = bm;
        VK_CHECK(vk_create_compute_pipelines(VK_NULL_HANDLE, 1, &ci, &blur_pipe));
        for (int i = 0; i < NRES; i++) {
            VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool,
                                              .descriptorSetCount = 1, .pSetLayouts = &dlayout};
            VK_CHECK(vkAllocateDescriptorSets(g_vk.dev, &ai, &ssets[i]));
            VK_CHECK(vkAllocateDescriptorSets(g_vk.dev, &ai, &bsets[i]));
        }
    }
    if (rtr_reflections()) {
        VkDescriptorSetLayoutBinding rb[11] = {
            {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {8, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo rl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 11, .pBindings = rb};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &rl, NULL, &rlayout));
        VkPushConstantRange rr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 160};
        VkPipelineLayoutCreateInfo rpl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &rlayout,
                                          .pushConstantRangeCount = 1, .pPushConstantRanges = &rr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &rpl, NULL, &rplayout));
        VkShaderModule rm = vk_compile_glsl(k_refl_src, STAGE_COMPUTE, "rt_reflect");
        if (!rm) FATAL("[rt] the reflection shader did not compile\n");
        VkComputePipelineCreateInfo rci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = rplayout,
                                           .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                     .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = rm, .pName = "main"}};
        VK_CHECK(vk_create_compute_pipelines(VK_NULL_HANDLE, 1, &rci, &refl_pipe));
        cc_on = mode && (getenv("SAVAGEWIND_RT_REFL_CACHE") ? atoi(getenv("SAVAGEWIND_RT_REFL_CACHE")) != 0 : from_env() || g_settings.rt_offscreen);
        VkShaderModule fm = vk_compile_glsl(k_fill_src, STAGE_COMPUTE, "rt_fill");
        if (!fm) FATAL("[rt] the colour cache's shader did not compile\n");
        rci.stage.module = fm;
        VK_CHECK(vk_create_compute_pipelines(VK_NULL_HANDLE, 1, &rci, &fill_pipe));
        // (without the cache: a few cells, so the binding has something)
        buf_make(&ccache, cc_on ? (uint64_t)(PIDX_CAP / 3 + 1) * CC_K * 4 : 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
        LOG("[rt] reflections: the colour cache %s, %u MB\n", cc_on ? "on" : "off", (unsigned)(ccache.size >> 20));
        buf_make(&ll_buf, (uint64_t)NRES * 2 * LL_ROOM, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        memset(ll_buf.ptr, 0, ll_buf.size);
        if (getenv("SAVAGEWIND_RT_LL_GLOW")) ll_glow = (float)fmin(fmax(atof(getenv("SAVAGEWIND_RT_LL_GLOW")), 0.0), 64.0);
        for (int i = 0; i < NRES; i++) {
            VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool,
                                              .descriptorSetCount = 1, .pSetLayouts = &rlayout};
            VK_CHECK(vkAllocateDescriptorSets(g_vk.dev, &ai, &rsets[i]));
            VK_CHECK(vkAllocateDescriptorSets(g_vk.dev, &ai, &rsets_late[i]));
        }
        if (rtr_indirect()) {
            // (SAVAGEWIND_RT_GI_STRENGTH=<x>: how much of the light sent back is added; SAVAGEWIND_RT_GI_RANGE=<m>: how far
            //  the rays go; SAVAGEWIND_RT_GI_SHADE=<lo>:<hi>: how lit a point may be, its colour over its albedo, for all of
            //  the bounce and for none)
            float sv[7] = {getenv("SAVAGEWIND_RT_GI_STRENGTH") ? (float)atof(getenv("SAVAGEWIND_RT_GI_STRENGTH")) : 0.35f,
                           getenv("SAVAGEWIND_RT_GI_RANGE") ? (float)atof(getenv("SAVAGEWIND_RT_GI_RANGE")) : 25.0f, 2.0f, 5.0f,
                           rtr_ao(), getenv("SAVAGEWIND_RT_AO_RANGE") ? (float)atof(getenv("SAVAGEWIND_RT_AO_RANGE")) : 1.5f,
                           getenv("SAVAGEWIND_RT_AO_SUN") ? (float)atof(getenv("SAVAGEWIND_RT_AO_SUN")) : 0.5f};
            if (getenv("SAVAGEWIND_RT_GI_SHADE")) sscanf(getenv("SAVAGEWIND_RT_GI_SHADE"), "%f:%f", &sv[2], &sv[3]);
            VkSpecializationMapEntry se[7] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4}, {4, 16, 4}, {5, 20, 4}, {6, 24, 4}};
            VkSpecializationInfo spi = {7, se, sizeof sv, sv};
            VkShaderModule gm = vk_compile_glsl(k_gi_src, STAGE_COMPUTE, "rt_gi");
            if (!gm) FATAL("[rt] the indirect light's shader did not compile\n");
            rci.stage.module = gm;
            rci.stage.pSpecializationInfo = &spi;
            VK_CHECK(vk_create_compute_pipelines(VK_NULL_HANDLE, 1, &rci, &gi_pipe));
            for (int i = 0; i < NRES; i++) {
                VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool,
                                                  .descriptorSetCount = 1, .pSetLayouts = &rlayout};
                VK_CHECK(vkAllocateDescriptorSets(g_vk.dev, &ai, &gsets[i]));
                VK_CHECK(vkAllocateDescriptorSets(g_vk.dev, &ai, &gsets_late[i]));
            }
            LOG("[rt] indirect light: strength %.2f, rays up to %.0f m, in the shade %.2f to %.2f\n", sv[0], sv[1], sv[2], sv[3]);
        }
    }
    VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = QN * NRES};
    VK_CHECK(vkCreateQueryPool(g_vk.dev, &qi, NULL, &qpool));
    VkQueryPoolCreateInfo ci2 = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                 .queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, .queryCount = NRES};
    VK_CHECK(vkCreateQueryPool(g_vk.dev, &ci2, NULL, &cpool));
    LOG("[rt] buffers: %u MB of vertices, %u x %u MB of indices\n", (unsigned)(cap.size >> 20), NIDX, (unsigned)((uint64_t)ICAP * 4 >> 20));
}

// A device fault's address, named against ray tracing's buffers (#1291: a "read invalid" on AMD in the first frames
// after a save loads): the buffer holding it, or the nearest one below and above it
void rtr_name_address(uint64_t a) {
    if (!inited) return;
    struct { const char *name; const Buf *b; } k[] = {
        {"captured vertices", &cap}, {"indices 0", &idx[0]}, {"indices 1", &idx[1]}, {"indices 2", &idx[2]},
        {"mesh indices", &pidx}, {"mesh structures", &as_arena}, {"build scratch", &scratch}, {"top level", &tlas_buf},
        {"one structure", &blas_buf}, {"instance", &inst_buf}, {"instances 0", &inst_ring[0]}, {"instances 1", &inst_ring[1]},
        {"instances 2", &inst_ring[2]}, {"colour cache", &ccache}, {"stats", &stats}};
    const char *below = NULL, *above = NULL;
    uint64_t db = ~0ull, da = ~0ull;
    for (size_t i = 0; i < sizeof k / sizeof *k; i++) {
        const Buf *b = k[i].b;
        if (!b->addr || !b->size) continue;
        if (a >= b->addr && a < b->addr + b->size) {
            LOG("[rt] the fault's address is in %s, at +%#llx of %#llx\n", k[i].name, (unsigned long long)(a - b->addr),
                (unsigned long long)b->size);
            if (b == &as_arena && meshes) {  // (whose structure: a mesh of the table, or one let go)
                uint64_t o = a - b->addr;
                for (uint32_t m = 0; m < MESH_CAP; m++)
                    if (meshes[m].key && o >= meshes[m].as_off && o < meshes[m].as_off + meshes[m].as_room)
                        LOG("[rt]   a mesh's: built %u, seen frame %llu, drawn %llu (now %llu), %u triangles\n", meshes[m].built,
                            (unsigned long long)meshes[m].seen, (unsigned long long)meshes[m].drawn, (unsigned long long)cur_frame,
                            meshes[m].count / 3);
                for (uint32_t d = 0; d < n_dead; d++)
                    if (o >= dead[d].as_off && o < dead[d].as_off + dead[d].as_room)
                        LOG("[rt]   a mesh let go: submission %llu (done %llu)\n", (unsigned long long)dead[d].seq,
                            (unsigned long long)vk_completed_seq());
            }
            return;
        }
        if (a >= b->addr + b->size && a - (b->addr + b->size) < db) db = a - (b->addr + b->size), below = k[i].name;
        if (a < b->addr && b->addr - a < da) da = b->addr - a, above = k[i].name;
    }
    LOG("[rt] the fault's address is in none of ray tracing's buffers: %#llx past the end of %s, %#llx before %s "
        "(meshes %u, mesh indices used %u of %u, structures %llu of %llu bytes, vertices this frame %u of %u)\n",
        (unsigned long long)db, below ? below : "-", (unsigned long long)da, above ? above : "-", n_meshes, pidx_cur, PIDX_CAP,
        (unsigned long long)as_cur, (unsigned long long)as_arena.size, vcur, vcap);
}

VkDescriptorBufferInfo rtr_cap_info(void) {
    init();
    return (VkDescriptorBufferInfo){cap.buf, 0, VK_WHOLE_SIZE};
}

// ---- results of the frames whose work is done
static void results_take(bool all) {
    for (int i = 0; i < NRES; i++) {
        Res *r = &res[i];
        if (!r->used) continue;
        if (r->seq > vk_completed_seq()) {
            if (!all) continue;
            vk_wait_seq(r->seq);
        }
        r->used = false;
        const uint32_t *s = (const uint32_t *)((const uint8_t *)stats_host.ptr + 64 * r->slot);
        if (own_buf.ptr) {  // (the housings this pass found: not solid for the frames after)
            const uint32_t *ob = (const uint32_t *)((const uint8_t *)own_buf.ptr + (uint64_t)OWN_ROOM * (uint32_t)r->slot);
            for (uint32_t i = 0; i < ob[0] && i < LL_MAX; i++)
                for (int k = 0; k < 3; k++)
                    if (ob[4 + i * 8 + 4 + k]) own_add(ob[4 + i * 8 + 4 + k] - 1);
        }
        uint64_t ts[QN] = {0}, csize = 0;
        // (the late reflections may be in a later submission: their two stay 0 when not done yet, and are not counted)
        vkGetQueryPoolResults(g_vk.dev, qpool, (uint32_t)r->slot * QN, QN, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT);
        if (compact) vkGetQueryPoolResults(g_vk.dev, cpool, (uint32_t)r->slot, 1, 8, &csize, 8, VK_QUERY_RESULT_64_BIT);
        double per = g_vk.props.limits.timestampPeriod / 1e6;
        double t_blas = (double)(ts[1] - ts[0]) * per, t_tlas = (double)(ts[2] - ts[1]) * per, t_trace = (double)(ts[3] - ts[2]) * per;
        tsum.blas += t_blas, tsum.tlas += t_tlas, tsum.trace += t_trace, tsum.n++;
        if (ts[5] < ts[3] || ts[5] > ts[4]) ts[5] = ts[4];
        ssum.t += (double)(ts[5] - ts[3]) * per, ssum.refl += (double)(ts[4] - ts[5]) * per, ssum.n++;
        if (ts[6] && ts[7] > ts[6]) ssum.late += (double)(ts[7] - ts[6]) * per, ssum.n_late++;
        n_flush++;
        if (n_flush % (uint64_t)log_every == 1 || r->shot) {
            uint32_t geo_px = s[0] - s[1];
            double g = geo_px ? 100.0 / geo_px : 0;
            LOG("[rt] frame %llu (before fs %016llx): %u meshes, %u triangles (%u from shadow passes), %u vertices, %u cameras | "
                "structure %.1f MB (%.0f bytes a triangle%s), scratch %.1f MB | GPU ms: build %.2f, top level %.2f, 2 rays a pixel %.2f "
                "(mean of %llu: %.2f / %.2f / %.2f)\n",
                (unsigned long long)r->frame, (unsigned long long)r->fs, r->ngeo, r->tris, r->tris_shadow, r->verts, r->ncam,
                r->blas_bytes / 1048576.0, r->tris ? (double)(csize ? csize : r->blas_bytes) / r->tris : 0, csize ? ", compacted" : ", as built",
                r->scratch_bytes / 1048576.0, t_blas, t_tlas, t_trace, (unsigned long long)tsum.n, tsum.blas / tsum.n, tsum.tlas / tsum.n,
                tsum.trace / tsum.n);
            if (mode)
                LOG("[rt]   meshes: %u kept (%.1f MB of structures, %.1f MB of indices, %u resets); this frame %u built from nothing "
                    "(%u triangles), %u refitted, %u waiting | let go so far %llu\n", r->meshes, r->blas_bytes / 1048576.0,
                    pidx_cur * 4 / 1048576.0, r->resets,
                    r->n_built, r->tris_built, r->ngeo - r->n_built, r->n_wait, (unsigned long long)n_evicted);
            LOG("[rt]   %ux%u: %u pixels, sky %u (rays hit there: %u), depth 0: %u | of the %u with geometry: within 0.5%% %.2f%%, within 2%% "
                "%.2f%%, only without alpha-tested %.2f%%, an alpha-tested one there %.2f%%, no hit %.2f%%, hit nearer %.2f%%, hit farther %.2f%% | not captured: %llu full, "
                "%llu camera, %llu frames dropped\n",
                r->w, r->h, s[0], s[1], s[9], s[2], geo_px, s[3] * g, s[4] * g, s[5] * g, s[10] * g, s[6] * g, s[7] * g, s[8] * g,
                (unsigned long long)n_full, (unsigned long long)n_badcam, (unsigned long long)n_dropped);
            if (late_log.draws) LOG("[rt]   left out, drawn after the structure was built (the frame before): %u draws, %u indices\n", late_log.draws, late_log.verts);
            static const char *const why[7] = {"not a triangle list", "no depth test", "blended", "no camera block", "instanced", "program not built",
                                               "another pass writing the scene's depth"};
            for (int k = 0; k < 7; k++)
                if (left_log[k].draws)
                    LOG("[rt]   left out, %s: %u draws (%u writing depth), %u indices, e.g. fs %016llx\n", why[k], left_log[k].draws,
                        left_log[k].dw, left_log[k].verts, (unsigned long long)left_log[k].fs);
            if (rtr_shadows())
                LOG("[rt]   sun shadows (mode %d): %ux%u mask, GPU %.2f ms (mean of %llu)%s\n", shadow_env(), mask_w, mask_h,
                    ssum.n ? ssum.t / ssum.n : 0.0, (unsigned long long)ssum.n, r->sun ? "" : " | NO SUN this frame: the game's shadows");
            if (rtr_reflections())
                LOG("[rt]   reflections: %ux%u, GPU %.2f ms at the flush, %.2f ms again after the late draws (means of %llu, %llu)\n",
                    refl_w, refl_h, ssum.n ? ssum.refl / ssum.n : 0.0, ssum.n_late ? ssum.late / ssum.n_late : 0.0,
                    (unsigned long long)ssum.n, (unsigned long long)ssum.n_late);
            ssum.t = ssum.refl = ssum.late = 0, ssum.n = ssum.n_late = 0;
            LOG("[rt]   CPU (translating thread): %.3f ms a frame\n", tsum.n ? cpu_ns_log / 1e6 / tsum.n : 0.0);
            cpu_ns_log = 0;
            tsum.blas = tsum.tlas = tsum.trace = 0, tsum.n = 0;
        }
        if (r->shot && shot_host.ptr) {
            char path[64];
            snprintf(path, sizeof path, "rt_%06llu.png", (unsigned long long)r->frame);
            vk_save_png(path, shot_host.ptr, r->w, r->h);
            LOG("[rt] %s saved\n", path);
        }
    }
}

// A room let go: one with the holes next to it, and given back to the end when it reaches it. Holes kept apart cut
// the arenas into rooms too small for a mesh, and each mesh that found none reset the whole table (at 280 fps, where
// meshes come and go five times as often, 1298 resets in a session: their frames lacked the shadow maps' meshes and
// kept the game's own shadows, which flashed in and out, #1338)
static void hole_add(int a, uint64_t off, uint64_t size) {
    if (!size) return;
    for (uint32_t i = 0; i < n_holes[a];) {
        Hole *h = &holes[a][i];
        if (h->off + h->size == off) off = h->off, size += h->size;
        else if (off + size == h->off) size += h->size;
        else { i++; continue; }
        *h = holes[a][--n_holes[a]];
        i = 0;  // (grown: a hole already passed may touch it now)
    }
    if (a == 0 && off + size == as_cur) { as_cur = off; return; }
    if (a == 1 && off + size == pidx_cur) { pidx_cur = (uint32_t)off; return; }
    if (n_holes[a] == holes_cap[a]) holes[a] = realloc(holes[a], sizeof(Hole) * (holes_cap[a] = holes_cap[a] ? holes_cap[a] * 2 : 1024));
    holes[a][n_holes[a]++] = (Hole){off, size};
}

static bool hole_take(int a, uint64_t size, uint64_t *off) {
    for (uint32_t i = 0; i < n_holes[a]; i++) {
        Hole *h = &holes[a][i];
        if (h->size < size) continue;
        *off = h->off;
        h->off += size, h->size -= size;
        if (!h->size) *h = holes[a][--n_holes[a]];
        return true;
    }
    return false;
}

// A mesh let go: its structure is in no frame the GPU still has (it was last used KEEP_FRAMES ago)
static void mesh_drop(Mesh *m) {
    if (m->as) fn.destroy(g_vk.dev, m->as, NULL);
    hole_add(0, m->as_off, m->as_room);
    hole_add(1, m->ifirst, m->count);
    as_used -= m->as_room;
    *m = (Mesh){.key = TOMB};
    n_meshes--, n_tomb++, n_evicted++;
}

// No room for a new mesh: every mesh no draw asked for in KEEP_FRAMES frames is let go now, however recently in time,
// before the whole table is. At 280 fps the meshes of the last 4 s filled the arena on AMD (its structures are bigger:
// 200-290 bytes a triangle) and each reset rebuilt everything, frames with the game's own shadows: flashing (#1338).
// Only the marks are left in the table (this frame's draws point into it); meshes_sweep makes it again.
static bool meshes_make_room(void) {
    uint64_t before = n_evicted;
    for (uint32_t i = 0; i < MESH_CAP; i++)
        if ((meshes[i].key & 1) && meshes[i].seen + KEEP_FRAMES < cur_frame) mesh_drop(&meshes[i]);
    return n_evicted != before;
}

// Meshes no draw asked for in a while are let go, a part of the table a frame; the table is made again when it holds
// too many of their marks.
static void meshes_sweep(void) {
    for (uint32_t i = 0; i < MESH_CAP / 64; i++) {
        Mesh *m = &meshes[sweep_at];
        sweep_at = (sweep_at + 1) & (MESH_CAP - 1);
        if (!(m->key & 1) || m->seen + KEEP_FRAMES >= cur_frame || frame_ns - m->seen_ns < KEEP_NS) continue;
        mesh_drop(m);
    }
    // (made again in time: a mesh's mark is room only once the table is. Open areas at a high draw distance keep 25000
    //  meshes, and with their marks they filled the half of it that was used: everything was let go and built again, a
    //  flash of the game's own shadows, #1338)
    if (n_tomb < MESH_CAP / 8 && n_meshes + n_tomb < MESH_MAX - MESH_CAP / 16) return;
    if (n_tomb < MESH_CAP / 64) return;  // (full of meshes: making it again would gain nothing)
    Mesh *old = meshes;
    meshes = calloc(MESH_CAP, sizeof *meshes);
    for (uint32_t i = 0; i < MESH_CAP; i++) {
        if (!(old[i].key & 1)) continue;
        uint32_t ms = (uint32_t)(old[i].key >> 40) & (MESH_CAP - 1);
        while (meshes[ms].key) ms = (ms + 1) & (MESH_CAP - 1);
        meshes[ms] = old[i];
    }
    free(old);
    n_tomb = 0;
}

// (the mesh table full in the middle of a frame: made again at the next frame's start, #1586)
static bool reset_wanted;
static void meshes_reset(void);

// The last frame's draws did not fit in the capture buffer: a bigger one from this frame on. A mesh takes the range of
// its lowest to its highest index, and a shrine is a few vertex buffers of tens of thousands of vertices drawn by short
// index lists of what is in view, all over them: 120 draws of 100000 indices took 2.5 million of the 4 million vertices,
// and the draws after them (shadow casters, characters) were missing from the structure (#1686). The old buffer is let go
// once no submission uses it: draws already recorded write to it, and the draw that began this frame has it in its set.
static struct { Buf b; uint64_t seq; } cap_old;
static bool cap_grow(void) {
    if (cap_old.b.buf && cap_old.seq <= vk_completed_seq()) buf_free(&cap_old.b);
    static uint32_t most = VCAP_MAX;
    uint64_t lim = g_vk.props.limits.maxStorageBufferRange / 16;
    if (most > lim) most = (uint32_t)lim;
    if (vwant < vcap || vcap >= most || cap_old.b.buf) return false;
    uint64_t n = (vwant + vwant / 4 + (1u << 20) - 1) & ~(uint64_t)((1u << 20) - 1);
    if (n > most) n = most;
    Buf b = {0};
    if (!buf_try_make(&b, n * 16, CAP_USAGE, false)) {
        LOG("[rt] captured vertices: no video memory for %u MB, staying at %u MB\n", (unsigned)(n * 16 >> 20), (unsigned)(cap.size >> 20));
        most = vcap;
        return false;
    }
    LOG("[rt] captured vertices: %u MB did not hold a frame's %llu, now %u MB\n", (unsigned)(cap.size >> 20), (unsigned long long)vwant,
        (unsigned)(n * 16 >> 20));
    cap_old.b = cap, cap_old.seq = vk_pending_seq();
    cap = b, vcap = (uint32_t)n;
    return true;
}

static bool new_frame(uint64_t frame) {  // false: the draw that begins it can't be captured (cap_grow)
    if (ngeo) n_dropped++;  // (captured and never built: no draw asked for the flush)
    cur_frame = frame;
    frame_ns = SDL_GetTicksNS();
    ngeo = vcur = icur = ncam = tris_shadow = sh_lost = 0;
    bool grown = cap_grow();
    images_free_old();
    vwant = 0;
    if (reset_wanted) reset_wanted = false, meshes_reset();
    as_grow = false;  // (a mesh that found no room last frame and then found some: no reason to grow)
    have_origin = have_scene = have_eye = have_sun = memo_ok = false;
    ring = (ring + 1) % NIDX;
    if (idx_seq[ring] > vk_completed_seq()) vk_wait_seq(idx_seq[ring]);
    results_take(false);
    uint32_t k = 0;
    for (uint32_t i = 0; i < n_dead; i++) {
        if (dead[i].seq <= vk_completed_seq()) {
            if (dead[i].as) fn.destroy(g_vk.dev, dead[i].as, NULL);
            hole_add(0, dead[i].as_off, dead[i].as_room);
            hole_add(1, dead[i].ifirst, dead[i].count);
        } else dead[k++] = dead[i];
    }
    n_dead = k;
    if (mode) meshes_sweep();
    return !grown;
}

static void dead_add(const Mesh *m) {
    if (n_dead == dead_cap) dead = realloc(dead, sizeof *dead * (dead_cap = dead_cap ? dead_cap * 2 : 256));
    dead[n_dead].as = m->as;
    dead[n_dead].as_off = m->as_off, dead[n_dead].as_room = m->as_room;
    dead[n_dead].ifirst = m->ifirst, dead[n_dead].count = m->count;
    dead[n_dead++].seq = vk_pending_seq();
}

// The mesh table full, or no room for indices or structures: everything is let go and made again as it is drawn (a
// frame of full builds). When it was the structures', their arena grows by half (up to as_cap_max): AMD's structures
// are 1.5 to 2 times NVIDIA's, and on an RX 9070 XT at 280 fps the meshes in use filled 384 MB every few seconds, each
// time a frame with the game's own shadows: flashing (#1338)
static void meshes_reset(void) {
    LOG("[rt] meshes: all made again (%u kept and %u marks of %u, %u of %u indices, %llu of %llu MB of structures)\n", n_meshes, n_tomb,
        MESH_MAX, pidx_cur, PIDX_CAP, (unsigned long long)(as_cur >> 20), (unsigned long long)(as_arena.size >> 20));
    wait_idle();
    // (the last frame's reflections, traced again after the water or blended into their history, are recorded later
    //  in this frame: they would trace its top level, whose meshes are let go here and whose indices and colours the
    //  new meshes write over at once)
    late_pending = hist_pending = false;
    for (uint32_t i = 0; i < MESH_CAP; i++) if (meshes[i].key && meshes[i].as) fn.destroy(g_vk.dev, meshes[i].as, NULL);
    for (uint32_t i = 0; i < n_dead; i++) if (dead[i].as) fn.destroy(g_vk.dev, dead[i].as, NULL);  // (their room: the arenas start over)
    n_dead = 0;
    if (as_grow && as_arena.size < as_cap_max) {  // (no structure is left in it now, and the GPU is done with it)
        uint64_t size = (as_arena.size + as_arena.size / 2 + (1ull << 20) - 1) & ~((1ull << 20) - 1), old = as_arena.size;
        if (size > as_cap_max) size = as_cap_max;
        buf_free(&as_arena);
        if (buf_try_make(&as_arena, size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false)) {
            LOG("[rt] mesh structures: %llu MB did not hold the meshes in use, now %llu MB (at most %llu MB)\n",
                (unsigned long long)(old >> 20), (unsigned long long)(size >> 20), (unsigned long long)(as_cap_max >> 20));
        } else {
            LOG("[rt] mesh structures: no video memory for %llu MB, staying at %llu MB\n", (unsigned long long)(size >> 20),
                (unsigned long long)(old >> 20));
            as_cap_max = old;
            buf_make(&as_arena, old, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false);
        }
    }
    as_grow = false;
    memset(meshes, 0, sizeof *meshes * MESH_CAP);
    n_meshes = n_tomb = pidx_cur = 0;
    cc_all = true, n_fresh = 0;
    as_cur = as_used = 0;
    n_holes[0] = n_holes[1] = 0;
    ngeo = 0;  // (this frame's draws so far point into the table)
    n_resets++;
}

static uint64_t index_hash(uint64_t iaddr, uint32_t itype, uint32_t count) {
    uint32_t isz = itype == 0 ? 1 : itype == 1 ? 2 : 4;
    const uint8_t *s = (const uint8_t *)(uintptr_t)iaddr;
    uint64_t h = mvec_mix(count, itype), w;
    uint32_t n = count * isz;
    if (n <= 96) { for (uint32_t i = 0; i < n; i++) h = mvec_mix(h, s[i]); return h; }
    static int full = -1;  // (testing) SAVAGEWIND_RT_FULLHASH=1: every index
    if (full < 0) full = getenv("SAVAGEWIND_RT_FULLHASH") != NULL;
    if (full) { for (uint32_t i = 0; i + 8 <= n; i += 8) { memcpy(&w, s + i, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; } return h; }
    for (uint32_t i = 0; i < 32; i += 8) { memcpy(&w, s + i, 8); h = mvec_mix(h, w); }
    for (uint32_t i = 0; i < 32; i += 8) { memcpy(&w, s + (n / 2 & ~7u) + i, 8); h = mvec_mix(h, w); }
    for (uint32_t i = 0; i < 32; i += 8) { memcpy(&w, s + n - 32 + i, 8); h = mvec_mix(h, w); }
    return h;
}

// The mesh of a draw (mode 1 / 2): found, or made (its indices copied, its structure given room). NULL: no room.
static Mesh *mesh_get(uint64_t geo, uint64_t iaddr, uint32_t itype, uint32_t count1, uint32_t first, uint32_t inst, bool opaque) {
    mesh_bad = false;
    uint32_t count = count1 * inst;  // (an instanced draw: its instances one after the other, as one mesh)
    uint32_t os = (uint32_t)(geo * 0x9E3779B97F4A7C15ull >> 48) & (MESH_CAP - 1);
    while (ords[os].frame == cur_frame && ords[os].geo != geo) os = (os + 1) & (MESH_CAP - 1);
    if (ords[os].frame != cur_frame) ords[os].frame = cur_frame, ords[os].geo = geo, ords[os].n = 0;
    uint64_t key = mvec_mix(geo, ords[os].n++) | 1;
    uint32_t ms = (uint32_t)(key >> 40) & (MESH_CAP - 1);
    while (meshes[ms].key && meshes[ms].key != key) ms = (ms + 1) & (MESH_CAP - 1);
    Mesh *m = &meshes[ms];
    uint64_t ih = mvec_mix(iaddr ? index_hash(iaddr, itype, count1) : mvec_mix(count1, first), inst);
    if (m->key && m->ihash == ih && m->count == count && m->opaque == opaque) { m->seen = cur_frame, m->seen_ns = frame_ns; return m; }
    if (!m->key && n_meshes + n_tomb >= MESH_MAX) return NULL;
    // its indices, rebased
    uint64_t ifirst = pidx_cur;
    bool ihole = hole_take(1, count, &ifirst);
    if (!ihole && (uint64_t)pidx_cur + count > PIDX_CAP) return NULL;
    uint32_t *dst = (uint32_t *)pidx.ptr + ifirst, lo = ~0u, hi = 0;
    if (iaddr) {
        if (itype == 0) {
            const uint8_t *s = (const uint8_t *)(uintptr_t)iaddr;
            for (uint32_t i = 0; i < count1; i++) { uint32_t x = s[i]; dst[i] = x; if (x < lo) lo = x; if (x > hi) hi = x; }
        } else if (itype == 1) {
            const uint16_t *s = (const uint16_t *)(uintptr_t)iaddr;
            for (uint32_t i = 0; i < count1; i++) { uint32_t x = s[i]; dst[i] = x; if (x < lo) lo = x; if (x > hi) hi = x; }
        } else {
            const uint32_t *s = (const uint32_t *)(uintptr_t)iaddr;
            for (uint32_t i = 0; i < count1; i++) { uint32_t x = s[i]; dst[i] = x; if (x < lo) lo = x; if (x > hi) hi = x; }
        }
        if (hi - lo >= (1u << 21)) { mesh_bad = true; if (ihole) hole_add(1, ifirst, count); return NULL; }  // (a restart index or garbage)
        for (uint32_t i = 0; i < count1; i++) dst[i] -= lo;
    } else {
        lo = first, hi = first + count1 - 1;
        for (uint32_t i = 0; i < count1; i++) dst[i] = i;
    }
    uint32_t stride = hi - lo + 1;
    if ((uint64_t)stride * inst >= (1u << 21)) { mesh_bad = true; if (ihole) hole_add(1, ifirst, count); return NULL; }
    for (uint32_t k = 1; k < inst; k++)
        for (uint32_t i = 0; i < count1; i++) dst[k * count1 + i] = dst[i] + k * stride;
    hi = lo + stride * inst - 1;
    VkAccelerationStructureGeometryKHR g = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
        .flags = opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0,
        .geometry.triangles = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                               .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexStride = 16, .maxVertex = hi - lo,
                               .indexType = VK_INDEX_TYPE_UINT32}};
    VkAccelerationStructureBuildGeometryInfoKHR bi = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &g};
    VkAccelerationStructureBuildSizesInfoKHR bs = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    uint32_t ntris = count / 3;
    fn.sizes(g_vk.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &ntris, &bs);
    uint64_t room = (bs.accelerationStructureSize + 255) & ~255ull, at = as_cur;
    bool ahole = hole_take(0, room, &at);
    if (!ahole && at + room > as_arena.size) { as_grow = true; if (ihole) hole_add(1, ifirst, count); return NULL; }
    if (m->key) {  // (another mesh where this one was: the old one's room is free once this frame's work is recorded)
        dead_add(m);  // (its room too, once the GPU is past it: not to the next new mesh of this frame)
        as_used -= m->as_room;
    } else n_meshes++;
    *m = (Mesh){.key = key, .as_size = bs.accelerationStructureSize, .build_scratch = bs.buildScratchSize,
                .update_scratch = bs.updateScratchSize, .ihash = ih, .seen = cur_frame, .seen_ns = frame_ns, .as_off = at, .as_room = room,
                .ifirst = (uint32_t)ifirst, .count = count, .lo = lo, .nverts = hi - lo + 1, .stride = stride, .opaque = opaque};
    // (what rt_glass_is matches a shape by; an instanced draw or one with no indices is no window)
    if (glass_wanted() && iaddr && inst == 1 && vb0 && vb0_size >= RT_GLASS_HEAD) m->vcrc = rt_glass_crc(vb0, RT_GLASS_HEAD);
    else m->glass = 1;
    as_used += room;
    if (cc_on > 0) {  // (its cells of the colour cache held another mesh's colours; next to the last range: one range)
        uint32_t f0 = (uint32_t)ifirst / 3, fn_ = count / 3;
        if (n_fresh && fresh[n_fresh * 2 - 2] + fresh[n_fresh * 2 - 1] == f0) fresh[n_fresh * 2 - 1] += fn_;
        else {
            if (n_fresh == fresh_cap) fresh = realloc(fresh, sizeof *fresh * 2 * (fresh_cap = fresh_cap ? fresh_cap * 2 : 256));
            fresh[n_fresh * 2] = f0, fresh[n_fresh * 2 + 1] = fn_;
            n_fresh++;
        }
    }
    VkAccelerationStructureCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, .buffer = as_arena.buf,
                                               .offset = at, .size = bs.accelerationStructureSize,
                                               .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR};
    VK_CHECK(fn.create(g_vk.dev, &ci, NULL, &m->as));
    VkAccelerationStructureDeviceAddressInfoKHR ai = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
                                                      .accelerationStructure = m->as};
    m->as_addr = fn.as_addr(g_vk.dev, &ai);
    if (!ahole) as_cur = at + room;
    if (!ihole) pidx_cur += count;
    return m;
}

static bool invert4(const double m[16], double o[16]) {
    double inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (!(fabs(det) > 1e-30)) return false;
    for (int i = 0; i < 16; i++) o[i] = inv[i] / det;
    return true;
}

static void view_position(const float *v, double p[3]) {  // the camera of a rigid 3x4 view, row-major
    p[0] = -((double)v[0] * v[3] + (double)v[4] * v[7] + (double)v[8] * v[11]);
    p[1] = -((double)v[1] * v[3] + (double)v[5] * v[7] + (double)v[9] * v[11]);
    p[2] = -((double)v[2] * v[3] + (double)v[6] * v[7] + (double)v[10] * v[11]);
}

// rc_m of a camera block: clip -> the frame's space (world axes, relative to the frame's origin); false: not a camera
static bool camera_matrix(const float *cam, int kind, float out[16]) {
    if (memo_ok && kind == memo_kind && cam == memo_cam && !memcmp(cam, memo_blk, sizeof memo_blk)) { memcpy(out, memo_m, sizeof memo_m); return true; }
    const float *v = cam, *pf = cam + 28;
    for (int i = 0; i < 44; i++) if (!isfinite(cam[i])) return false;
    double det = (double)v[0] * ((double)v[5] * v[10] - (double)v[6] * v[9]) - (double)v[1] * ((double)v[4] * v[10] - (double)v[6] * v[8]) +
                 (double)v[2] * ((double)v[4] * v[9] - (double)v[5] * v[8]);
    if (!(fabs(fabs(det) - 1.0) < 1e-3)) return false;  // (not a rotation: some other block at slot 3)
    double p[16], pinv[16], pos[3], nm[12];
    for (int i = 0; i < 16; i++) p[i] = pf[i];
    view_position(v, pos);
    bool persp = pf[15] == 0.0f && pf[14] == -1.0f;
    if (persp) {
        // view = nm * clip: view z is minus clip w, and x and y follow from it; clip z is not used (far away z / w is
        // 1 minus very little, and the depth it gave back was noise: the first check matched only what stood near)
        if (pf[0] == 0.0f || pf[5] == 0.0f || pf[1] != 0.0f || pf[3] != 0.0f || pf[4] != 0.0f || pf[7] != 0.0f || pf[12] != 0.0f || pf[13] != 0.0f)
            return false;
        double n_[12] = {1.0 / p[0], 0, 0, p[2] / p[0], 0, 1.0 / p[5], 0, p[6] / p[5], 0, 0, 0, -1};
        memcpy(nm, n_, sizeof nm);
    } else {  // (an orthographic one: clip w is 1, the inverse's rows are the affine map)
        if (!invert4(p, pinv)) return false;
        memcpy(nm, pinv, sizeof nm);
        // (a shadow map's camera looks along its -z, down the light: its +z, in the world's axes, points at the sun)
        if (kind == 2 && !have_sun) { sun[0] = v[8], sun[1] = v[9], sun[2] = v[10]; have_sun = true; }
    }
    if (!have_origin) {
        if (persp) memcpy(origin, pos, sizeof origin);
        else {  // (a shadow map's camera before the scene's: the previous frame's scene camera is near enough)
            const MvecCamera *mc = mvec_camera(true);
            if (!mc || !mc->valid) return false;
            view_position(mc->view, origin);
        }
        have_origin = true;
    }
    double rt[9] = {v[0], v[4], v[8], v[1], v[5], v[9], v[2], v[6], v[10]};  // (the view's rotation, transposed)
    // The scene's pass may hold more than one world, each drawn with a camera of its own that stands for the same eye:
    // inside a Divine Beast the dungeon and the land around it are 3.7 km apart in their coordinates and line up on
    // screen. What they share is the view space: a perspective camera of that pass is placed by the first one's
    // rotation and position, whatever its own.
    bool eye = persp && kind == 1;
    if (eye) {
        if (!have_eye) { memcpy(eye_rt, rt, sizeof rt); memcpy(eye_pos, pos, sizeof pos); have_eye = true; }
        memcpy(rt, eye_rt, sizeof rt);
        memcpy(pos, eye_pos, sizeof pos);
    }
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 4; c++) {
            double s = 0;
            for (int k = 0; k < 3; k++) s += rt[r * 3 + k] * nm[k * 4 + c];
            out[r * 4 + c] = (float)s;
        }
    for (int k = 0; k < 3; k++) out[12 + k] = (float)(pos[k] - origin[k]);
    out[15] = 0;
    memo_cam = cam;
    memo_kind = kind;
    memcpy(memo_blk, cam, sizeof memo_blk);
    memcpy(memo_m, out, sizeof memo_m);
    memo_ok = true;
    return true;
}

static bool capture_(uint64_t frame, uint64_t geo, const float *cam, uint64_t iaddr, uint32_t itype, uint32_t count, uint32_t first,
                     int32_t base_vertex, uint32_t inst, uint32_t base_inst, bool opaque, int cull, int kind, float pc[RTR_PUSH / 4]);
bool rtr_capture(uint64_t frame, uint64_t geo, const float *cam, uint64_t iaddr, uint32_t itype, uint32_t count, uint32_t first,
                 int32_t base_vertex, uint32_t inst, uint32_t base_inst, bool opaque, int cull, int kind, float pc[RTR_PUSH / 4]) {
    uint64_t t0 = SDL_GetTicksNS();
    bool ok = capture_(frame, geo, cam, iaddr, itype, count, first, base_vertex, inst, base_inst, opaque, cull, kind, pc);
    cpu_ns += SDL_GetTicksNS() - t0;
    return ok;
}

static bool capture_(uint64_t frame, uint64_t geo, const float *cam, uint64_t iaddr, uint32_t itype, uint32_t count, uint32_t first,
                     int32_t base_vertex, uint32_t inst, uint32_t base_inst, bool opaque, int cull, int kind, float pc[RTR_PUSH / 4]) {
    memset(pc, 0, RTR_PUSH);
    int32_t off = TRASH;
    memcpy(&pc[16], &off, 4);
    init();
    if (frame != cur_frame && !new_frame(frame)) return false;
    // (the frame's structure is built. The scene's draws that come after it, the characters and the water, are captured
    //  all the same while the reflections wait to be traced again: rtr_reflect_late adds them to the top level)
    bool after = frame == flushed_frame;
    if (after && !(kind == 1 && late_pending && mode && cam)) { if (kind == 1) late.draws++, late.verts += count; return false; }
    if (count < 3 || count % 3) return false;
    if (!inst) inst = 1;
    if (inst > 1 && (!mode || (uint64_t)count * inst > 600000)) return false;  // (mode 0 has no instances; a field of grass is too much)
    if (ngeo == MAX_GEO || (!mode && (uint64_t)icur + count > ICAP)) { n_full++; return false; }
    float m[16];
    // (a draw of the scene's pass whose vertex shader reads no camera block makes its clip position some other way:
    //  it is the scene's clip space all the same, and the scene camera's matrix places it)
    if (!cam) {
        if (!have_scene) { n_badcam++; return false; }
        memcpy(m, scene_m, sizeof m);
    } else if (!camera_matrix(cam, kind, m)) { n_badcam++; return false; }
    uint32_t *dst = (uint32_t *)idx[ring].ptr + icur, lo = ~0u, hi = 0;
    Mesh *mesh = NULL;
    if (mode) {
        mesh = mesh_get(geo, iaddr, itype, count, first, inst, opaque);
        if (!mesh && mesh_bad) return false;  // (letting meshes go would not help it)
        if (!mesh) {
            static uint64_t last_room;
            if (last_room != frame) {  // (meshes not used lately make room first: once a frame, a whole-table pass)
                last_room = frame;
                if (meshes_make_room()) mesh = mesh_get(geo, iaddr, itype, count, first, inst, opaque);
            }
            // (still no room: the table is made again at the next frame's start, and this frame's later draws wait.
            //  Made again here, in the middle of the frame, it lost the device in a shrine with the indirect light on,
            //  #1586)
            if (!mesh && !after) reset_wanted = true;
            if (!mesh) { n_full++; if (kind == 2) sh_lost += count / 3 * inst; return false; }
        }
        lo = mesh->lo, hi = mesh->lo + mesh->nverts - 1;
        off = iaddr ? (int32_t)vcur - (int32_t)lo - base_vertex : (int32_t)vcur - (int32_t)first;
    } else if (iaddr) {
        if (itype == 0) {
            const uint8_t *s = (const uint8_t *)(uintptr_t)iaddr;
            for (uint32_t i = 0; i < count; i++) { uint32_t x = s[i]; dst[i] = x; if (x < lo) lo = x; if (x > hi) hi = x; }
        } else if (itype == 1) {
            const uint16_t *s = (const uint16_t *)(uintptr_t)iaddr;
            for (uint32_t i = 0; i < count; i++) { uint32_t x = s[i]; dst[i] = x; if (x < lo) lo = x; if (x > hi) hi = x; }
        } else {
            const uint32_t *s = (const uint32_t *)(uintptr_t)iaddr;
            for (uint32_t i = 0; i < count; i++) { uint32_t x = s[i]; dst[i] = x; if (x < lo) lo = x; if (x > hi) hi = x; }
        }
        if (hi - lo >= (1u << 21)) return false;  // (a restart index or garbage)
        for (uint32_t i = 0; i < count; i++) dst[i] -= lo;
        off = (int32_t)vcur - (int32_t)lo - base_vertex;  // (gl_VertexIndex: the index plus the base vertex)
    } else {
        lo = first, hi = first + count - 1;
        for (uint32_t i = 0; i < count; i++) dst[i] = i;
        off = (int32_t)vcur - (int32_t)first;
    }
    uint32_t nverts = hi - lo + 1;
    vwant += nverts;
    if ((uint64_t)vcur + nverts > vcap - 1) {  // (the last slot: what TRASH clamps to)
        n_full++;
        if (kind == 2) sh_lost += (mesh ? mesh->count : count) / 3;
        return false;
    }
    if (after && !have_scene) return false;
    if (kind == 1 && cam) {
        if (!have_scene) {
            if (cam[43] != 0.0f || cam[42] != -1.0f) { n_badcam++; return false; }  // (the scene's camera is a perspective)
            memcpy(scene_m, m, sizeof scene_m);
            scene_p[0] = cam[38], scene_p[1] = cam[39];
            memcpy(scene_proj, cam + 28, sizeof scene_proj);
            have_scene = true;
            ncam = 1;
        }
        else if (memcmp(scene_m, m, sizeof m) && ncam < 2) {
            ncam = 2;
            static int logged;
            if (logged++ < 3)
                LOG("[rt] a second camera in the G-buffer pass: projection %g %g %g %g / %g %g (the scene's %g %g), position from the "
                    "first %g %g %g\n", cam[28], cam[33], cam[30], cam[34], cam[38], cam[39], scene_p[0], scene_p[1], m[12], m[13], m[14]);
        }
    } else if (kind != 1) {
        tris_shadow += count / 3;
    }
    bool cover = cull & 8;
    cull &= 7;
    if (cull && cam && cam[28] * cam[33] < 0.0f) cull = 3 - cull;  // (a projection that mirrors: the windings swap)
    geos[ngeo++] = (Geo){vcur, nverts, icur, mesh ? mesh->count / 3 : count / 3, opaque, (uint8_t)kind, (uint8_t)(cull & 3), (uint8_t)(cull >> 2 & 1), cover, mesh};
    int32_t si[2] = {mesh ? (int32_t)mesh->stride : 0, (int32_t)base_inst};
    memcpy(&pc[17], si, 8);
    vcur += nverts;
    if (!mode) icur += count;
    memcpy(pc, m, 64);
    memcpy(&pc[16], &off, 4);
    return true;
}

// ---- the frame's structures and the check
typedef struct {
    VkCommandBuffer cb;
    uint32_t ngeo;
    VkAccelerationStructureGeometryKHR *geo;
    VkAccelerationStructureBuildRangeInfoKHR *range;
    VkBuildAccelerationStructureFlagsKHR flags;
    VkAccelerationStructureBuildGeometryInfoKHR *infos;  // (mode 1 / 2: a build or a refit a mesh, ngeo of them)
    const VkAccelerationStructureBuildRangeInfoKHR **pranges;
    uint64_t inst_addr;
    uint32_t ninst;
    uint64_t scratch_addr;
    VkImageView depth;
    VkSampler sampler;
    int slot;
    uint32_t w, h;
    float pc[22];
    bool shot, img_new;
    bool reflect, refl_on, refl_new, prev_new;  // (reflections: refl_on: the image exists; reflect: traced this frame)
    bool defer;  // (not at the flush: traced again after the late draws, as the frame before was)
    bool late;   // (rtr_reflect_late's pass: its own descriptor sets, rsets_late / gsets_late)
    VkImageView normal, albedo;
    VkImageView prev;  // (prev_view as the frame was set up: rtr_scene_done may change it before this is recorded)
    VkSampler lsampler;
    uint32_t *fresh, n_fresh;  // (the colour cache's ranges to clear; cc_all: all of it)
    bool cc_use;  // (Video > Off-screen reflections, as the frame was set up)
    bool cc_all, fill;  // (fill: the colour cache is filled in this pass)
    float rpc[40];
    uint32_t ll_off;  // (the local lights' list of this pass, in ll_buf)
    bool shadows, mask_new;  // (the sun shadow mask: traced, or marked not this frame's when there is no sun)
    uint32_t mw, mh;
    float spc[34];
    float bpc[38];  // (the shadow filter's: the check's, the mask's size, whether it accumulates, pm)
} Job;

static Job late_job;

static void barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

// The reflections' pass: at the flush, or later in the frame (rtr_reflect_late) with the G-buffer as it is then.
static void refl_body(VkCommandBuffer cb, Job *j, bool fill) {
    VkWriteDescriptorSetAccelerationStructureKHR wa = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                                                       .accelerationStructureCount = 1, .pAccelerationStructures = &tlas};
    VkDescriptorImageInfo di0 = {j->sampler, j->depth, VK_IMAGE_LAYOUT_GENERAL};
    if (j->refl_new) {
        VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_NONE,
                                    .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                    .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                    .image = refl, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
        vkCmdPipelineBarrier2(cb, &di);
        ib.image = radd;
        vkCmdPipelineBarrier2(cb, &di);
        ib.image = rhist;
        vkCmdPipelineBarrier2(cb, &di);
        VkClearColorValue cz = {.float32 = {0, 0, 0, 0}};
        VkImageSubresourceRange rz = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, rhist, VK_IMAGE_LAYOUT_GENERAL, &cz, 1, &rz);
        if (gi) {
            ib.image = gi;
            vkCmdPipelineBarrier2(cb, &di);
            ib.image = gihist;
            vkCmdPipelineBarrier2(cb, &di);
            vkCmdClearColorImage(cb, gi, VK_IMAGE_LAYOUT_GENERAL, &cz, 1, &rz);
            vkCmdClearColorImage(cb, gihist, VK_IMAGE_LAYOUT_GENERAL, &cz, 1, &rz);
        }
        barrier(cb);
    }
    if (j->defer) return;
    if (j->reflect) {
        VkDescriptorSet rs = (j->late ? rsets_late : rsets)[j->slot];
        VkDescriptorImageInfo r_out = {VK_NULL_HANDLE, refl_view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo r_nrm = {j->sampler, j->normal, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo r_prev = {j->lsampler, j->prev, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo r_dbg = {VK_NULL_HANDLE, img_view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo r_alb = {j->sampler, j->albedo ? j->albedo : j->normal, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo r_add = {VK_NULL_HANDLE, radd_view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo r_hist = {j->lsampler, rhist_view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo r_cc = {ccache.buf, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo r_ll = {ll_buf.buf, j->ll_off, LL_ROOM};
        VkWriteDescriptorSet rw[11] = {
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = rs, .dstBinding = 10, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &r_ll},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = rs, .dstBinding = 9, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &r_cc},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = rs, .dstBinding = 8, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &r_hist},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = rs, .dstBinding = 6, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &r_alb},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = rs, .dstBinding = 7, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &r_add},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &wa, .dstSet = rs, .dstBinding = 0, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = rs, .dstBinding = 1, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &di0},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = rs, .dstBinding = 2, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &r_out},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = rs, .dstBinding = 3, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &r_nrm},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = rs, .dstBinding = 4, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &r_prev},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = rs, .dstBinding = 5, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &r_dbg}};
        vkUpdateDescriptorSets(g_vk.dev, 11, rw, 0, NULL);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, rplayout, 0, 1, &rs, 0, NULL);
        vkCmdPushConstants(cb, rplayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 160, j->rpc);
        static int fill_every = -1;
        static uint64_t fill_n;
        if (fill_every < 0) {
            const char *e = getenv("SAVAGEWIND_RT_FILL_EVERY");
            fill_every = e ? atoi(e) : 1;
        }
        bool do_fill = fill && fill_every > 0 && (fill_n++ % (uint64_t)fill_every) == 0;
        if (do_fill) {  // (the colour cache first: what is on screen this frame, for the rays that leave it)
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, fill_pipe);
            vkCmdDispatch(cb, ((j->w + 1) / 2 + 7) / 8, ((j->h + 1) / 2 + 7) / 8, 1);
            barrier(cb);
        }
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, refl_pipe);
        vkCmdDispatch(cb, (refl_w + 7) / 8, (refl_h + 7) / 8, 1);
        barrier(cb);
        if (gi_pipe && gi) {  // (the indirect light: the reflections' bindings, its own image and history)
            VkDescriptorSet gs = (j->late ? gsets_late : gsets)[j->slot];
            VkDescriptorImageInfo g_out = {VK_NULL_HANDLE, gi_view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo g_hist = {j->lsampler, gihist_view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet gw[11];
            memcpy(gw, rw, sizeof gw);
            for (int i = 0; i < 11; i++) {
                gw[i].dstSet = gs;
                if (gw[i].dstBinding == 2) gw[i].pImageInfo = &g_out;
                if (gw[i].dstBinding == 8) gw[i].pImageInfo = &g_hist;
            }
            vkUpdateDescriptorSets(g_vk.dev, 11, gw, 0, NULL);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, rplayout, 0, 1, &gs, 0, NULL);
            // (its mode: the reflections' with bit 19, which it has no use for, set when it was turned off since the
            //  start: it then adds nothing; turning it on needs the composition passes translated with it)
            float gpc[40];
            memcpy(gpc, j->rpc, sizeof gpc);
            int32_t gm;
            memcpy(&gm, &gpc[19], 4);
            gm = (gm & ~(1 << 19 | 1 << 23)) | (gi_light() ? 0 : 1 << 19);
            // (bit 23, free in this pass: the ambient occlusion turned off since the start)
            if (!from_env() && !getenv("SAVAGEWIND_RT_AO") && !g_settings.rt_ao) gm |= 1 << 23;
            memcpy(&gpc[19], &gm, 4);
            vkCmdPushConstants(cb, rplayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 160, gpc);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, gi_pipe);
            vkCmdDispatch(cb, (gi_w + 7) / 8, (gi_h + 7) / 8, 1);
            barrier(cb);
        }
    } else {  // (.a 0: nothing traced, the game's cube stays)
        VkClearColorValue cc = {.float32 = {0, 0, 0, 0}};
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, refl, VK_IMAGE_LAYOUT_GENERAL, &cc, 1, &rg);
        vkCmdClearColorImage(cb, radd, VK_IMAGE_LAYOUT_GENERAL, &cc, 1, &rg);
        if (gi) vkCmdClearColorImage(cb, gi, VK_IMAGE_LAYOUT_GENERAL, &cc, 1, &rg);
    }
}

static void refl_late_rec(void *arg) {
    Job *j = arg;
    VkCommandBuffer cb = j->cb;
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, (uint32_t)j->slot * QN + 6);
    for (uint32_t i = 0; i < j->n_fresh; i++)
        vkCmdFillBuffer(cb, ccache.buf, (uint64_t)j->fresh[i * 2] * CC_K * 4, (uint64_t)j->fresh[i * 2 + 1] * CC_K * 4, 0);
    if (j->n_fresh) barrier(cb);
    free(j->fresh);
    if (j->ngeo) {  // (the meshes drawn after the flush, and the top level again with them)
        fn.build(cb, j->ngeo, j->infos, j->pranges);
        barrier(cb);
        VkAccelerationStructureGeometryKHR tg = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
            .geometry.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                                   .data.deviceAddress = j->inst_addr}};
        VkAccelerationStructureBuildGeometryInfoKHR ti = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
            .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR, .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
            .dstAccelerationStructure = tlas, .geometryCount = 1, .pGeometries = &tg, .scratchData.deviceAddress = j->scratch_addr};
        VkAccelerationStructureBuildRangeInfoKHR tr = {.primitiveCount = j->ninst};
        const VkAccelerationStructureBuildRangeInfoKHR *ptr = &tr;
        fn.build(cb, 1, &ti, &ptr);
        barrier(cb);
    }
    refl_body(cb, j, cc_on > 0 && j->cc_use);
    barrier(cb);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, (uint32_t)j->slot * QN + 7);
    free(j->geo);
    free(j->range);
    free(j->infos);
    free(j->pranges);
    free(j);
}

// The frame's reflections kept for the next frame's accumulation: after the last trace of the frame (rtr_reflect_done)
static void refl_hist_rec(void *arg) {
    Job *j = arg;
    if (j->reflect && refl && rhist) {
        barrier(j->cb);
        VkImageCopy hc = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .extent = {refl_w, refl_h, 1}};
        vkCmdCopyImage(j->cb, refl, VK_IMAGE_LAYOUT_GENERAL, rhist, VK_IMAGE_LAYOUT_GENERAL, 1, &hc);
        if (gi) {
            hc.extent = (VkExtent3D){gi_w, gi_h, 1};
            vkCmdCopyImage(j->cb, gi, VK_IMAGE_LAYOUT_GENERAL, gihist, VK_IMAGE_LAYOUT_GENERAL, 1, &hc);
        }
        barrier(j->cb);
    }
    free(j);
}

static void flush_rec(void *arg) {
    Job *j = arg;
    VkCommandBuffer cb = j->cb;
    uint32_t q = (uint32_t)j->slot * QN;
    vkCmdResetQueryPool(cb, qpool, q, QN);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, q);
    VkAccelerationStructureBuildGeometryInfoKHR bi = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = j->flags, .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .dstAccelerationStructure = blas,
        .geometryCount = j->ngeo, .pGeometries = j->geo, .scratchData.deviceAddress = j->scratch_addr};
    const VkAccelerationStructureBuildRangeInfoKHR *pr = j->range;
    if (j->infos) { if (j->ngeo) fn.build(cb, j->ngeo, j->infos, j->pranges); }
    else fn.build(cb, 1, &bi, &pr);
    barrier(cb);
    if (compact) {
        vkCmdResetQueryPool(cb, cpool, (uint32_t)j->slot, 1);
        fn.props(cb, 1, &blas, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, cpool, (uint32_t)j->slot);
    }
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, q + 1);
    VkAccelerationStructureGeometryKHR tg = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .geometry.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                               .data.deviceAddress = j->inst_addr}};
    VkAccelerationStructureBuildGeometryInfoKHR ti = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
        .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR, .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .dstAccelerationStructure = tlas, .geometryCount = 1, .pGeometries = &tg, .scratchData.deviceAddress = j->scratch_addr};
    VkAccelerationStructureBuildRangeInfoKHR tr = {.primitiveCount = j->ninst};
    const VkAccelerationStructureBuildRangeInfoKHR *ptr = &tr;
    fn.build(cb, 1, &ti, &ptr);
    if (j->img_new) {
        VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_NONE,
                                    .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                    .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                    .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
        vkCmdPipelineBarrier2(cb, &di);
    }
    vkCmdFillBuffer(cb, stats.buf, 0, 64, 0);
    barrier(cb);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, q + 2);
    VkDescriptorSet set = dsets[j->slot];
    VkWriteDescriptorSetAccelerationStructureKHR wa = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                                                       .accelerationStructureCount = 1, .pAccelerationStructures = &tlas};
    VkDescriptorImageInfo di0 = {j->sampler, j->depth, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo di1 = {VK_NULL_HANDLE, img_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo db = {stats.buf, 0, 64};
    VkWriteDescriptorSet w[4] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &wa, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &di0},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 2, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &di1},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 3, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &db}};
    vkUpdateDescriptorSets(g_vk.dev, 4, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, playout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 88, j->pc);
    static int check = -1;  // SAVAGEWIND_RT_CHECK=0: no rays (what the capture and the structures cost alone)
    if (check < 0) check = getenv("SAVAGEWIND_RT_CHECK") ? atoi(getenv("SAVAGEWIND_RT_CHECK")) != 0 : from_env();  // (testing only: never from the options)
    if (check) vkCmdDispatch(cb, (j->w + 7) / 8, (j->h + 7) / 8, 1);
    if (own_pipe && *(const uint32_t *)((const uint8_t *)own_buf.ptr + (uint64_t)OWN_ROOM * (uint32_t)j->slot)) {
        VkDescriptorSet os = own_sets[j->slot];
        VkDescriptorBufferInfo ob = {own_buf.buf, (uint64_t)OWN_ROOM * (uint32_t)j->slot, OWN_ROOM};
        VkWriteDescriptorSet ow[2] = {
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &wa, .dstSet = os, .dstBinding = 0, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = os, .dstBinding = 3, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &ob}};
        vkUpdateDescriptorSets(g_vk.dev, 2, ow, 0, NULL);
        struct { float reach; uint32_t mask; } op = {OWN_R, 8u | 16u};  // (solid meshes, and the housings already known)
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, own_pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, playout, 0, 1, &os, 0, NULL);
        vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, &op);
        vkCmdDispatch(cb, 1, 1, 1);
        // (its answers are read from the mapped buffer, with the pass's results: results_take. The memory is coherent.)
        VkBufferMemoryBarrier2 hb = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                     .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                     .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                     .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = own_buf.buf,
                                     .offset = (uint64_t)OWN_ROOM * (uint32_t)j->slot, .size = OWN_ROOM};
        VkDependencyInfo hd = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &hb};
        vkCmdPipelineBarrier2(cb, &hd);
    }
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, q + 3);
    if (j->mw) {
        if (j->mask_new) {
            VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_NONE,
                                        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .image = mask, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
            vkCmdPipelineBarrier2(cb, &di);
            ib.image = maskf;
            vkCmdPipelineBarrier2(cb, &di);
            ib.image = maskh;
            vkCmdPipelineBarrier2(cb, &di);
            VkClearColorValue cz = {.float32 = {0, 0, 0, 0}};
            VkImageSubresourceRange rz = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cb, maskh, VK_IMAGE_LAYOUT_GENERAL, &cz, 1, &rz);
            barrier(cb);
        }
        if (j->shadows) {
            VkDescriptorSet ss = ssets[j->slot];
            VkDescriptorImageInfo dm = {VK_NULL_HANDLE, mask_view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet sw[4];
            memcpy(sw, w, sizeof sw);
            for (int i = 0; i < 4; i++) sw[i].dstSet = ss;
            sw[2].pImageInfo = &dm;
            vkUpdateDescriptorSets(g_vk.dev, 4, sw, 0, NULL);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, shadow_pipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, playout, 0, 1, &ss, 0, NULL);
            vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 136, j->spc);
            vkCmdDispatch(cb, (j->mw + 7) / 8, (j->mh + 7) / 8, 1);
            barrier(cb);
            VkDescriptorSet bs = bsets[j->slot];
            VkDescriptorImageInfo bsrc = {j->sampler, mask_view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo bdst = {VK_NULL_HANDLE, maskf_view, VK_IMAGE_LAYOUT_GENERAL};
            for (int i = 0; i < 4; i++) sw[i].dstSet = bs;
            sw[1].pImageInfo = &bsrc;
            sw[2].pImageInfo = &bdst;
            vkUpdateDescriptorSets(g_vk.dev, 4, sw, 0, NULL);
            VkDescriptorImageInfo bhist = {vk_default_sampler(true), maskh_view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet hw = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bs, .dstBinding = 4, .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &bhist};
            vkUpdateDescriptorSets(g_vk.dev, 1, &hw, 0, NULL);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, blur_pipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, playout, 0, 1, &bs, 0, NULL);
            vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 152, j->bpc);
            vkCmdDispatch(cb, (j->mw + 7) / 8, (j->mh + 7) / 8, 1);
            barrier(cb);
            VkImageCopy mc = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .extent = {j->mw, j->mh, 1}};
            vkCmdCopyImage(cb, maskf, VK_IMAGE_LAYOUT_GENERAL, maskh, VK_IMAGE_LAYOUT_GENERAL, 1, &mc);
        } else {  // (.g 0: not this frame's, the game's own shadow stays)
            VkClearColorValue cc = {.float32 = {1, 0, 0, 1}};
            VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cb, maskf, VK_IMAGE_LAYOUT_GENERAL, &cc, 1, &rg);
        }
    }
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, q + 5);
    if (j->refl_on && cc_on > 0) {
        if (j->cc_all) vkCmdFillBuffer(cb, ccache.buf, 0, VK_WHOLE_SIZE, 0);
        for (uint32_t i = 0; i < j->n_fresh && !j->cc_all; i++)
            vkCmdFillBuffer(cb, ccache.buf, (uint64_t)j->fresh[i * 2] * CC_K * 4, (uint64_t)j->fresh[i * 2 + 1] * CC_K * 4, 0);
        if (j->cc_all || j->n_fresh) barrier(cb);
    }
    if (j->refl_on) refl_body(cb, j, cc_on > 0 && j->fill && j->cc_use);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, qpool, q + 4);
    barrier(cb);
    VkBufferCopy bc = {0, 64ull * (uint64_t)j->slot, 64};
    vkCmdCopyBuffer(cb, stats.buf, stats_host.buf, 1, &bc);
    if (j->shot) {
        VkBufferImageCopy ic = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {j->w, j->h, 1}};
        vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, shot_host.buf, 1, &ic);
    }
    free(j->geo);
    free(j->range);
    free(j->infos);
    free(j->pranges);
    free(j->fresh);
    free(j);
}

static void image_make(VkImage *im, VkDeviceMemory *mem, VkImageView *view, VkFormat fmt, uint32_t w, uint32_t h) {
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            // (a copy's source too: the reflections, the indirect light and the shadow mask into their
                            //  histories; without it a driver may keep the image in a form its copies can't read)
                            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VK_CHECK(vkCreateImage(g_vk.dev, &ii, NULL, im));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g_vk.dev, *im, &mr);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                               .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VK_CHECK(vkAllocateMemory(g_vk.dev, &ai, NULL, mem));
    VK_CHECK(vkBindImageMemory(g_vk.dev, *im, *mem, 0));
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *im, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = fmt, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, view));
}

VkDescriptorImageInfo rtr_mask_info(void) {
    if (!mask_view) return (VkDescriptorImageInfo){vk_default_sampler(false), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL};
    return (VkDescriptorImageInfo){vk_default_sampler(true), maskf_view, VK_IMAGE_LAYOUT_GENERAL};
}

// A draw of the game's local light pass: its light (row 0 of its block: the radius; 3: the colour times the
// intensity, .w the source's size; 4: where it is in the world). Kept for the reflections of this frame's late pass
// and the next frame's.
void rtr_ll_light(const float *cb, uint32_t bytes) {
    if (!refl_pipe || !cb || bytes < 80) return;
    if (lamps_frame != cur_frame) lamps_frame = cur_frame, n_lamps = 0;
    if (n_lamps >= LL_MAX || !(cb[0] > 0.0f) || !(cb[12] + cb[13] + cb[14] > 0.0f)) return;
    for (int k = 0; k < 3; k++) lamps[n_lamps].pos[k] = cb[16 + k], lamps[n_lamps].col[k] = cb[12 + k];
    light_colour_apply(lamps[n_lamps].col);  // (Video > Colour > Light colours: the reflection's ball in the player's colour)
    lamps[n_lamps].radius = cb[0], lamps[n_lamps].size = cb[15];
    n_lamps++;
}

// A pass's list of them, relative to the frame's origin: this frame's when its lights are drawn already (the late
// pass), the frame before's otherwise; older ones are gone (daylight, another place).
static void ll_fill(Job *j) {
    j->ll_off = (uint32_t)((j->slot * 2 + (j->late ? 1 : 0)) * LL_ROOM);
    float *o = (float *)((uint8_t *)ll_buf.ptr + j->ll_off);
    uint32_t n = ll_glow > 0.0f && have_origin && lamps_frame + 1 >= cur_frame && lamps_frame <= cur_frame ? n_lamps : 0;
    for (uint32_t i = 0; i < n; i++) {
        float *l = o + 4 + i * 8;
        // (the block's colour is the light's power, tens of thousands for a lamp, and its source's size a centimetre:
        //  the ball takes the colour's hue at a flame's brightness in the lit scene, and a width from the light's reach)
        float top = fmaxf(fmaxf(lamps[i].col[0], lamps[i].col[1]), fmaxf(lamps[i].col[2], 1e-6f));
        for (int k = 0; k < 3; k++) l[k] = (float)(lamps[i].pos[k] - origin[k]), l[4 + k] = lamps[i].col[k] / top * 4.0f * ll_glow;
        l[3] = lamps[i].radius, l[7] = fminf(fmaxf(0.04f * lamps[i].radius, 0.1f), 0.4f);
    }
    // (testing) SAVAGEWIND_RT_LL_TEST=<ahead>:<up>:<aside>: one more light, a lamp's orange, that far ahead of the camera,
    // above it and to its side, in metres: a source with no flame drawn, so only its reflection shows
    static float tl[3] = {-1, 0, 0};
    if (tl[0] < 0) { tl[0] = 0; if (getenv("SAVAGEWIND_RT_LL_TEST")) sscanf(getenv("SAVAGEWIND_RT_LL_TEST"), "%f:%f:%f", &tl[0], &tl[1], &tl[2]); }
    if (tl[0] > 0 && ll_glow > 0.0f && have_origin && n < LL_MAX) {
        float *l = o + 4 + n++ * 8, fx = j->pc[3], fz = j->pc[11], fl = sqrtf(fx * fx + fz * fz);
        if (fl > 0) fx /= fl, fz /= fl; else fx = 0, fz = 1;
        l[0] = j->pc[12] + fx * tl[0] + fz * tl[2], l[1] = j->pc[13] + tl[1], l[2] = j->pc[14] + fz * tl[0] - fx * tl[2], l[3] = 6.0f;
        l[4] = 4.0f * ll_glow, l[5] = 2.0f * ll_glow, l[6] = 0.8f * ll_glow, l[7] = 0.25f;
    }
    memcpy(o, &n, 4);
}

void rtr_ll_data(uint32_t a[4], float o[4]) {
    static VkAccelerationStructureKHR of;
    static uint64_t addr;
    static int mask = -1;  // SAVAGEWIND_RT_LL_MASK=<n>: the instances the rays see (1: the scene's meshes; 2: the shadow maps' own)
    if (mask < 0) mask = getenv("SAVAGEWIND_RT_LL_MASK") ? atoi(getenv("SAVAGEWIND_RT_LL_MASK")) & 0xFF : 1;
    // (the row turned off while the game runs: the variants are compiled in, they take every ray as free)
    bool ok = tlas && have_origin && flushed_frame == cur_frame && (from_env() || g_settings.rt_local);
    if (ok && of != tlas) {
        VkAccelerationStructureDeviceAddressInfoKHR ai = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
                                                          .accelerationStructure = tlas};
        addr = fn.as_addr(g_vk.dev, &ai);
        of = tlas;
    }
    a[0] = ok ? (uint32_t)addr : 0, a[1] = ok ? (uint32_t)(addr >> 32) : 0, a[2] = ok, a[3] = (uint32_t)mask;
    for (int k = 0; k < 3; k++) o[k] = ok ? (float)origin[k] : 0.0f;
    o[3] = ok && atof(maxwell_rt_ll_size) > 0.0 ? (float)(cur_frame & 63u) * 0.61803399f : 0.0f;
}

void rtr_flush_albedo(VkImageView albedo) { albedo_next = albedo; }
bool rtr_reflect_waiting(void) { return late_pending; }
bool rtr_reflect_open(void) { return hist_pending; }
void rtr_reflect_late(VkCommandBuffer cb, VkImageView depth, VkImageView normal, VkImageView albedo) {
    if (!late_pending) return;
    late_pending = false;
    if (flushed_frame != cur_frame) return;  // (left by a frame before: this frame's captured meshes wait for their flush)
    Job *j = malloc(sizeof *j);
    *j = late_job;
    j->cb = cb, j->geo = NULL, j->range = NULL, j->infos = NULL, j->pranges = NULL, j->fresh = NULL, j->n_fresh = 0, j->cc_all = false;
    j->refl_new = false;
    j->late = true;
    if (ll_buf.ptr) ll_fill(j);
    if (depth) j->depth = depth;
    if (normal) j->normal = normal;
    if (albedo) j->albedo = albedo;
    if (!j->normal) j->reflect = false;
    if (!j->reflect) { free(j); return; }
    late_frame = cur_frame;
    uint32_t n = ngeo, nb = 0;
    ngeo = 0;
    j->ngeo = 0;
    if (n && mode && flushed_frame == cur_frame) {
        VkAccelerationStructureGeometryKHR *g = calloc(n, sizeof *g);
        VkAccelerationStructureBuildRangeInfoKHR *rg = calloc(n, sizeof *rg);
        VkAccelerationStructureBuildGeometryInfoKHR *infos = calloc(n, sizeof *infos);
        const VkAccelerationStructureBuildRangeInfoKHR **pranges = calloc(n, sizeof *pranges);
        VkAccelerationStructureInstanceKHR *in = inst_ring[ring].ptr;
        uint64_t scur = 0;
        uint32_t tris = 0;
        for (uint32_t i = 0; i < n && flush_ninst < MAX_GEO; i++) {
            const Geo *e = &geos[i];
            Mesh *m = e->mesh;
            bool build = !m->built || mode == 2;
            uint64_t need = ((build ? m->build_scratch : m->update_scratch) + scratch_align - 1) & ~(uint64_t)(scratch_align - 1);
            if (m->drawn == cur_frame || scur + need > SCRATCH_M - 65536) continue;
            g[nb] = (VkAccelerationStructureGeometryKHR){
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
                .flags = m->opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0,
                .geometry.triangles = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                                       .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexData.deviceAddress = cap.addr, .vertexStride = 16,
                                       .maxVertex = m->nverts - 1, .indexType = VK_INDEX_TYPE_UINT32,
                                       .indexData.deviceAddress = pidx.addr}};
            rg[nb] = (VkAccelerationStructureBuildRangeInfoKHR){.primitiveCount = e->ntris, .primitiveOffset = m->ifirst * 4, .firstVertex = e->vfirst};
            infos[nb] = (VkAccelerationStructureBuildGeometryInfoKHR){
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
                .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR,
                .mode = build ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR,
                .srcAccelerationStructure = build ? VK_NULL_HANDLE : m->as, .dstAccelerationStructure = m->as, .geometryCount = 1,
                .pGeometries = &g[nb], .scratchData.deviceAddress = ((scratch.addr + scratch_align - 1) & ~(uint64_t)(scratch_align - 1)) + scur};
            pranges[nb] = &rg[nb];
            nb++;
            scur += need;
            tris += e->ntris;
            m->built = 1;
            m->drawn = cur_frame;
            in[flush_ninst++] = (VkAccelerationStructureInstanceKHR){
                .transform = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}}, .instanceCustomIndex = m->ifirst / 3, .mask = 1 | (e->cover ? 0 : 32),
                .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR, .accelerationStructureReference = m->as_addr};
        }
        j->geo = g, j->range = rg, j->infos = infos, j->pranges = pranges, j->ngeo = nb, j->ninst = flush_ninst;
        idx_seq[ring] = vk_pending_seq();
        { static int ln; if (ln < 3) { ln++; LOG("[rt] late draws in the structure: %u meshes of %u draws, %u triangles\n", nb, n, tris); } }
    }
    if (cc_on > 0 && j->fresh == NULL) {  // (the late meshes' cells)
        j->fresh = fresh, j->n_fresh = n_fresh, j->cc_all = false;
        fresh = NULL, n_fresh = fresh_cap = 0;
    }
    { static int n; if (n < 2) { n++; LOG("[rt] reflections traced again after the late G-buffer draws (the water), %ux%u\n", j->w, j->h); } }
    vk_full_barrier(cb);
    rec_custom(refl_late_rec, j);
    vk_full_barrier(cb);
}
void rtr_reflect_done(VkCommandBuffer cb) {
    if (!hist_pending) return;
    hist_pending = late_pending = false;
    Job *j = malloc(sizeof *j);
    *j = late_job;
    j->cb = cb, j->geo = NULL, j->range = NULL, j->infos = NULL, j->pranges = NULL, j->fresh = NULL, j->n_fresh = 0, j->cc_all = false;
    vk_full_barrier(cb);
    rec_custom(refl_hist_rec, j);
    vk_full_barrier(cb);
}
VkDescriptorImageInfo rtr_gi_info(void) {
    if (!gi_view) return (VkDescriptorImageInfo){vk_default_sampler(false), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL};
    return (VkDescriptorImageInfo){vk_default_sampler(true), gi_view, VK_IMAGE_LAYOUT_GENERAL};
}
VkDescriptorImageInfo rtr_radd_info(void) {
    if (!radd_view) return (VkDescriptorImageInfo){vk_default_sampler(false), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL};
    return (VkDescriptorImageInfo){vk_default_sampler(true), radd_view, VK_IMAGE_LAYOUT_GENERAL};
}
VkDescriptorImageInfo rtr_refl_info(void) {
    if (!refl_view) return (VkDescriptorImageInfo){vk_default_sampler(false), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL};
    return (VkDescriptorImageInfo){vk_default_sampler(true), refl_view, VK_IMAGE_LAYOUT_GENERAL};
}

void rtr_scene_done(VkCommandBuffer cb, VkImage scene, VkFormat fmt, uint32_t w, uint32_t h) {
    if (!rtr_reflections()) return;
    if (!prev_img || w != prev_w || h != prev_h || fmt != prev_fmt) {
        // (another size or format: a new image; the old one goes once the GPU is done with it, the frame being recorded may read it)
        if (prev_img) image_retire(&prev_img, &prev_view, &prev_mem);
        image_make(&prev_img, &prev_mem, &prev_view, fmt, w, h);
        vk_image_init_layout(cb, prev_img, VK_IMAGE_ASPECT_COLOR_BIT);
        prev_w = w, prev_h = h, prev_fmt = fmt;
        LOG("[rt] reflections: the lit scene kept, %ux%u format %d\n", w, h, fmt);
    }
    vk_full_barrier(cb);
    VkImageCopy rg = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {w, h, 1}};
    rec_CmdCopyImage(cb, scene, VK_IMAGE_LAYOUT_GENERAL, prev_img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    vk_full_barrier(cb);
    prev_img_frame = cur_frame;
}

void rtr_flush(VkCommandBuffer cb, VkImageView depth, VkImageView normal, uint32_t w, uint32_t h, uint32_t mw, uint32_t mh,
               bool flip_y, bool depth01, uint64_t fs) {
    if (!ngeo) return;
    if (!have_scene || flushed_frame == cur_frame) { ngeo = 0; return; }
    flushed_frame = cur_frame;
    uint64_t cpu_t0 = SDL_GetTicksNS();
    late_log = late, late = (__typeof__(late)){0};  // (the frame before's)
    memcpy(left_log, left, sizeof left);
    memset(left, 0, sizeof left);
    uint32_t n = ngeo, tris = 0;
    VkAccelerationStructureGeometryKHR *g = calloc(n, sizeof *g);
    VkAccelerationStructureBuildRangeInfoKHR *rg = calloc(n, sizeof *rg);
    uint32_t *maxp = malloc(sizeof *maxp * n);
    VkAccelerationStructureBuildGeometryInfoKHR *infos = NULL;
    const VkAccelerationStructureBuildRangeInfoKHR **pranges = NULL;
    uint32_t nb = 0, n_built = 0, tris_built = 0, n_wait = 0, ninst = 0;
    uint64_t scur = 0, sh_tris = sh_lost, sh_wait = sh_lost;  // (the shadow maps' triangles this frame, and those left waiting or without room)
    if (mode) {
        // a build (a new mesh, within the frame's budget of triangles and scratch) or a refit for every mesh drawn,
        // each with scratch of its own, and an instance for each that has a structure
        infos = calloc(n, sizeof *infos);
        pranges = calloc(n, sizeof *pranges);
        VkAccelerationStructureInstanceKHR *in = inst_ring[ring].ptr;
        VkBuildAccelerationStructureFlagsKHR mf = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
        for (uint32_t i = 0; i < n; i++) {
            const Geo *e = &geos[i];
            Mesh *m = e->mesh;
            bool build = !m->built || mode == 2;
            uint64_t need = ((build ? m->build_scratch : m->update_scratch) + scratch_align - 1) & ~(uint64_t)(scratch_align - 1);
            if (m->drawn == cur_frame) continue;  // (the table gave two draws one mesh: a hash collision)
            if (e->kind == 2) sh_tris += e->ntris;
            if ((build && mode == 1 && n_built && tris_built + e->ntris > build_budget) || scur + need > SCRATCH_M - 65536) {
                n_wait++;
                if (e->kind == 2) sh_wait += e->ntris;
                continue;
            }
            g[nb] = (VkAccelerationStructureGeometryKHR){
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
                .flags = m->opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0,
                .geometry.triangles = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                                       .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexData.deviceAddress = cap.addr, .vertexStride = 16,
                                       .maxVertex = m->nverts - 1, .indexType = VK_INDEX_TYPE_UINT32,
                                       .indexData.deviceAddress = pidx.addr}};
            rg[nb] = (VkAccelerationStructureBuildRangeInfoKHR){.primitiveCount = e->ntris, .primitiveOffset = m->ifirst * 4, .firstVertex = e->vfirst};
            infos[nb] = (VkAccelerationStructureBuildGeometryInfoKHR){
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
                .flags = mf, .mode = build ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR,
                .srcAccelerationStructure = build ? VK_NULL_HANDLE : m->as, .dstAccelerationStructure = m->as, .geometryCount = 1,
                .pGeometries = &g[nb], .scratchData.deviceAddress = ((scratch.addr + scratch_align - 1) & ~(uint64_t)(scratch_align - 1)) + scur};
            pranges[nb] = &rg[nb];
            nb++;
            scur += need;
            if (build) n_built++, tris_built += e->ntris;
            m->built = 1;
            m->drawn = cur_frame;
            tris += e->ntris;
            // The game's face culling, for rays that ask for it (gl_RayFlagsCullBackFacingTrianglesEXT: the check's, which
            // must see what the rasterizer drew): the faces it culls are the instance's back faces.
            static int wind = -1;  // (testing) SAVAGEWIND_RT_WIND=1: the other winding
            static int nocull = -1;  // (testing) SAVAGEWIND_RT_NOCULL=1: no face is culled
            if (wind < 0) wind = getenv("SAVAGEWIND_RT_WIND") != NULL, nocull = getenv("SAVAGEWIND_RT_NOCULL") != NULL;
            // (mask 8, solid: what stops a lamp's light right by the lamp. Not a draw with both faces or one that glows,
            //  its glass, and not its housing: own_buf)
            // (mask 32: what the ambient occlusion's rays meet, all of the scene but the ground cover: k_gi_src)
            bool housing = e->cull && !e->glow && own_has(m->ifirst / 3), solid = e->cull && !e->glow && !housing;
            // (left out: window glass among the sun's casters, so the sun passes. The scene's own draw of the same glass
            //  stays, for reflections and the rest. Asked again each frame until the keys are read: glass stops the sun
            //  till then)
            if (e->kind == 2 && !m->glass) m->glass = (uint8_t)rt_glass_is(m->count, m->stride, m->vcrc);
            if (e->kind == 2 && m->glass == 2) continue;
            in[ninst++] = (VkAccelerationStructureInstanceKHR){
                .transform = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}}, .instanceCustomIndex = m->ifirst / 3, .mask = e->kind == 2 ? 2 : (solid ? 9 : housing ? 17 : 1) | (e->cover ? 0 : 32),
                .flags = !e->cull || nocull ? VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR
                                  : ((e->cull == 1) != (wind != 0)) ? VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR : 0,
                .accelerationStructureReference = m->as_addr};
        }
    }
    for (uint32_t i = 0; i < n && !mode; i++) {
        const Geo *e = &geos[i];
        g[i] = (VkAccelerationStructureGeometryKHR){
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
            .flags = e->opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0,
            .geometry.triangles = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                                   .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexData.deviceAddress = cap.addr, .vertexStride = 16,
                                   .maxVertex = e->nverts - 1, .indexType = VK_INDEX_TYPE_UINT32,
                                   .indexData.deviceAddress = idx[ring].addr}};
        rg[i] = (VkAccelerationStructureBuildRangeInfoKHR){.primitiveCount = e->ntris, .primitiveOffset = e->ifirst * 4, .firstVertex = e->vfirst};
        maxp[i] = e->ntris;
        tris += e->ntris;
    }
    VkBuildAccelerationStructureFlagsKHR flags = (fast_trace ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR
                                                            : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR) |
                                                 (compact ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR : 0);
    VkAccelerationStructureBuildGeometryInfoKHR bi = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = flags, .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = n, .pGeometries = g};
    VkAccelerationStructureBuildSizesInfoKHR bs = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    if (!mode) fn.sizes(g_vk.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, maxp, &bs);
    else bs.accelerationStructureSize = as_used, bs.buildScratchSize = scur;
    free(maxp);
    static uint64_t tlas_scratch;
    if (!tlas) {  // (sized for the most instances there can be)
        VkAccelerationStructureGeometryKHR tg = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
            .geometry.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR}};
        VkAccelerationStructureBuildGeometryInfoKHR ti = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
            .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR, .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
            .geometryCount = 1, .pGeometries = &tg};
        VkAccelerationStructureBuildSizesInfoKHR ts = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        uint32_t one = mode ? MAX_GEO : 1;
        fn.sizes(g_vk.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &ti, &one, &ts);
        tlas_scratch = ts.buildScratchSize;
        buf_make(&tlas_buf, ts.accelerationStructureSize + 4096, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false);
        VkAccelerationStructureCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, .buffer = tlas_buf.buf,
                                                   .size = ts.accelerationStructureSize, .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR};
        VK_CHECK(fn.create(g_vk.dev, &ci, NULL, &tlas));
        if (bs.buildScratchSize < ts.buildScratchSize) bs.buildScratchSize = ts.buildScratchSize;
    }
    // (grown, with room: everything submitted is waited for, and nothing recorded for the pending submission uses
    // them, one flush a frame)
    if (!mode && (bs.accelerationStructureSize > blas_buf.size || bs.buildScratchSize + 4096 > scratch.size)) {
        wait_idle();
        if (bs.accelerationStructureSize > blas_buf.size) {
            if (blas) fn.destroy(g_vk.dev, blas, NULL);
            buf_free(&blas_buf);
            uint64_t size = bs.accelerationStructureSize * 3 / 2;
            buf_make(&blas_buf, size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false);
            VkAccelerationStructureCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, .buffer = blas_buf.buf,
                                                       .size = size, .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR};
            VK_CHECK(fn.create(g_vk.dev, &ci, NULL, &blas));
            VkAccelerationStructureDeviceAddressInfoKHR ai = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
                                                              .accelerationStructure = blas};
            VkAccelerationStructureInstanceKHR in = {.transform = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}}, .mask = 0xFF,
                                                     .flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR,
                                                     .accelerationStructureReference = fn.as_addr(g_vk.dev, &ai)};
            memcpy(inst_buf.ptr, &in, sizeof in);
            LOG("[rt] structure buffer %.1f MB\n", size / 1048576.0);
        }
        if (bs.buildScratchSize + 4096 > scratch.size) {
            buf_free(&scratch);
            buf_make(&scratch, bs.buildScratchSize * 3 / 2 + 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
        }
    }
    bool img_made = false;
    if (w != img_w || h != img_h) {
        wait_idle();
        if (img) image_retire(&img, &img_view, &img_mem);
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VK_CHECK(vkCreateImage(g_vk.dev, &ii, NULL, &img));
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(g_vk.dev, img, &mr);
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                   .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        VK_CHECK(vkAllocateMemory(g_vk.dev, &ai, NULL, &img_mem));
        VK_CHECK(vkBindImageMemory(g_vk.dev, img, img_mem, 0));
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                    .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &img_view));
        results_take(true);
        buf_free(&shot_host);
        buf_make(&shot_host, (uint64_t)w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        img_w = w, img_h = h;
        img_made = true;
    }
    bool mask_made = false;
    {   // The game's shadow pass reads the mask texel for texel, so the mask is the pass's size. That size follows the
        // scene's: an upscaler or its mode turned on in play (FSR 1 Quality at 1280x720: the pass 427x240, the mask
        // made at 640x360), Video > Render resolution, the window. Read at the old size, the pass got the mask's top
        // left corner: shadows grown and out of place. Made again once a new size holds for 3 flushes in a row (a
        // pass of another size now and then reads the mask as it is: its corner or its edge, as before).
        static uint32_t want_w, want_h;
        static int held;
        if (mask && (mw != mask_w || mh != mask_h)) {
            held = mw == want_w && mh == want_h ? held + 1 : 1;
            want_w = mw, want_h = mh;
            if (held >= 3) {
                wait_idle();
                VkImage *ims[3] = {&mask, &maskf, &maskh};
                VkImageView *vs[3] = {&mask_view, &maskf_view, &maskh_view};
                VkDeviceMemory *ms[3] = {&mask_mem, &maskf_mem, &maskh_mem};
                for (int i = 0; i < 3; i++) {
                    image_retire(ims[i], vs[i], ms[i]);
                }
                held = 0;
            }
        } else {
            held = 0;
        }
    }
    if (rtr_shadows() && !mask) {
        // (at the size of the pass that asks; again when that size changes, above)
        image_make(&mask, &mask_mem, &mask_view, VK_FORMAT_R16G16B16A16_SFLOAT, mw, mh);
        image_make(&maskf, &maskf_mem, &maskf_view, VK_FORMAT_R16G16B16A16_SFLOAT, mw, mh);
        image_make(&maskh, &maskh_mem, &maskh_view, VK_FORMAT_R16G16B16A16_SFLOAT, mw, mh);
        mask_w = mw, mask_h = mh;
        mask_made = true;
        LOG("[rt] sun shadow mask %ux%u\n", mw, mh);
    }
    int slot = res_next;
    if (res[slot].used) { vk_wait_seq(res[slot].seq); results_take(false); }
    res_next = (res_next + 1) % NRES;
    bool shot_busy = false;
    for (int i = 0; i < NRES; i++) shot_busy |= res[i].used && res[i].shot;
    bool shot = shot_every > 0 && !shot_busy && cur_frame % (uint64_t)shot_every == 0;
    Job *j = calloc(1, sizeof *j);
    j->cb = cb, j->ngeo = mode ? nb : n, j->geo = g, j->range = rg, j->flags = flags;
    j->infos = infos, j->pranges = pranges;
    j->inst_addr = mode ? inst_ring[ring].addr : inst_buf.addr, j->ninst = mode ? ninst : 1;
    // (the top level's scratch: after the meshes' in mode 1 / 2, whose builds are done by then: the start of the buffer)
    j->scratch_addr = (scratch.addr + 4095) & ~4095ull;
    if (mode && tlas_scratch + 8192 > SCRATCH_M) FATAL("[rt] the top level's scratch does not fit\n");
    j->depth = depth, j->sampler = vk_default_sampler(false), j->slot = slot, j->w = w, j->h = h, j->shot = shot, j->img_new = img_made;
    if (own_buf.ptr) {  // (the lights whose housing this pass looks for: the frame's, or the frame before's)
        uint32_t *ob = (uint32_t *)((uint8_t *)own_buf.ptr + (uint64_t)OWN_ROOM * (uint32_t)slot);
        uint32_t n = have_origin && lamps_frame + 1 >= cur_frame && lamps_frame <= cur_frame ? n_lamps : 0;
        for (uint32_t i = 0; i < n; i++) {
            float *l = (float *)(ob + 4 + i * 8);
            for (int k = 0; k < 3; k++) l[k] = (float)(lamps[i].pos[k] - origin[k]);
            l[3] = 0;
            ob[4 + i * 8 + 4] = ob[4 + i * 8 + 5] = ob[4 + i * 8 + 6] = ob[4 + i * 8 + 7] = 0;
        }
        ob[0] = n;
    }
    memcpy(j->pc, scene_m, 64);
    static int view = -1, flip = -1;  // (testing) SAVAGEWIND_RT_VIEW=1: the depth buffer's distances, 2: the rays'; _FLIP: the other way up
    if (view < 0) view = getenv("SAVAGEWIND_RT_VIEW") ? atoi(getenv("SAVAGEWIND_RT_VIEW")) : 0;
    if (flip < 0) flip = getenv("SAVAGEWIND_RT_FLIP") != NULL;
    int32_t ip[4] = {(int32_t)w, (int32_t)h, ((int)flip_y ^ flip) | view << 8, depth01};
    memcpy(&j->pc[16], ip, 16);
    j->pc[20] = scene_p[0], j->pc[21] = scene_p[1];
    // this frame's space -> the previous frame's clip space: where a point was on screen then (the reflections' colour
    // and history, the shadow filter's history)
    bool cam_prev = have_eye && prev_cam_frame != ~1ull;
    float pm[16] = {0};
    if (cam_prev) {
        double v[16] = {0};
        for (int r = 0; r < 3; r++) {
            double t = 0;
            for (int c = 0; c < 3; c++) v[r * 4 + c] = prev_rt[c * 3 + r], t += prev_rt[c * 3 + r] * (origin[c] - prev_pos[c]);
            v[r * 4 + 3] = t;
        }
        v[15] = 1;
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) {
                double s = 0;
                for (int k = 0; k < 4; k++) s += (double)prev_proj[r * 4 + k] * v[k * 4 + c];
                pm[r * 4 + c] = (float)s;
            }
    }
    uint64_t prev_cam_was = prev_cam_frame;
    if (have_eye) {
        memcpy(prev_rt, eye_rt, sizeof prev_rt);
        memcpy(prev_pos, eye_pos, sizeof prev_pos);
        memcpy(prev_proj, scene_proj, sizeof prev_proj);
        prev_cam_frame = cur_frame;
    }
    j->cc_use = from_env() || g_settings.rt_offscreen;
    // Video > Ray tracing distance (at once): how far from the eye the effects are traced, past it the game's own
    // shadows and reflections (0: all the way). SAVAGEWIND_RT_DISTANCE=<m> (testing).
    static const float k_cam_far[3] = {100.0f, 300.0f, 0.0f};
    int dist_i = from_env() ? 2 : g_settings.rt_distance < 0 ? 0 : g_settings.rt_distance > 2 ? 2 : g_settings.rt_distance;
    float cam_far = getenv("SAVAGEWIND_RT_DISTANCE") ? (float)atof(getenv("SAVAGEWIND_RT_DISTANCE")) : k_cam_far[dist_i];
    // Video > Ray tracing samples (at once): 0..3 = 1, 2, 4, 8 rays a pixel, for the shadows and the reflections.
    // SAVAGEWIND_RT_REFL_SAMPLES=<1..8> (testing; with SAVAGEWIND_RT set, 1 unless given)
    int samp = from_env() ? 0 : g_settings.rt_samples < 0 ? 0 : g_settings.rt_samples > 3 ? 3 : g_settings.rt_samples;
    int rsamp = samp;
    if (getenv("SAVAGEWIND_RT_REFL_SAMPLES")) { int n = atoi(getenv("SAVAGEWIND_RT_REFL_SAMPLES")); rsamp = n >= 8 ? 3 : n >= 4 ? 2 : n >= 2 ? 1 : 0; }
    if (rtr_reflections()) {
        bool made = false;
        uint32_t rw = refl_full ? w : (w + 1) / 2, rh = refl_full ? h : (h + 1) / 2;
        if (refl && (rw != refl_w || rh != refl_h)) {  // (the window's size changed: the images follow it)
            wait_idle();
            VkImage *ims[5] = {&refl, &rhist, &radd, &gi, &gihist};
            VkImageView *vs[5] = {&refl_view, &rhist_view, &radd_view, &gi_view, &gihist_view};
            VkDeviceMemory *ms[5] = {&refl_mem, &rhist_mem, &radd_mem, &gi_mem, &gihist_mem};
            for (int i = 0; i < 5; i++) {
                if (!*ims[i]) continue;
                image_retire(ims[i], vs[i], ms[i]);
            }
        }
        if (!refl) {
            image_make(&refl, &refl_mem, &refl_view, VK_FORMAT_R16G16B16A16_SFLOAT, rw, rh);
            image_make(&rhist, &rhist_mem, &rhist_view, VK_FORMAT_R16G16B16A16_SFLOAT, rw, rh);
            image_make(&radd, &radd_mem, &radd_view, VK_FORMAT_R16G16B16A16_SFLOAT, rw, rh);
            refl_w = rw, refl_h = rh;
            if (gi_pipe) {
                gi_w = (w + 1) / 2, gi_h = (h + 1) / 2;
                image_make(&gi, &gi_mem, &gi_view, VK_FORMAT_R16G16B16A16_SFLOAT, gi_w, gi_h);
                image_make(&gihist, &gihist_mem, &gihist_view, VK_FORMAT_R16G16B16A16_SFLOAT, gi_w, gi_h);
            }
            made = true;
        }
        static int rmode = -1;  // (testing) SAVAGEWIND_RT_REFL_DEBUG: 1 the normals, 2 the rays' lengths, to the check's image
        static int nview = -1;  // SAVAGEWIND_RT_NORMAL_VIEW=1: the normals are in view space
        if (rmode < 0) rmode = getenv("SAVAGEWIND_RT_REFL_DEBUG") ? atoi(getenv("SAVAGEWIND_RT_REFL_DEBUG")) : 0;
        if (nview < 0) nview = getenv("SAVAGEWIND_RT_NORMAL_VIEW") ? atoi(getenv("SAVAGEWIND_RT_NORMAL_VIEW")) : 1;
        bool have_prev = prev_img && prev_img_frame == prev_cam_was && have_eye;
        j->refl_on = true, j->refl_new = made;
        j->reflect = have_prev && normal && w == img_w && h == img_h && refl;
        {   // (testing: SAVAGEWIND_RT_AB, as the shadows')
            static int rab = -1;
            if (rab < 0) rab = getenv("SAVAGEWIND_RT_AB") ? atoi(getenv("SAVAGEWIND_RT_AB")) : 0;
            extern uint64_t framepace_script_frame(uint64_t presented);
            if (rab > 0 && ((framepace_script_frame(cur_frame) / (uint64_t)rab) & 1)) j->reflect = false;
        }
        j->normal = normal, j->albedo = albedo_next, j->prev = prev_view, j->lsampler = vk_default_sampler(true);
        memcpy(j->rpc, j->pc, 88);
        static int accum = -1;  // SAVAGEWIND_RT_REFL_ACCUM=0: no accumulation over frames, the same pixel of each 2x2 every frame
        static uint32_t was_on, phase, rframe;
        if (accum < 0) accum = !(getenv("SAVAGEWIND_RT_REFL_ACCUM") && !atoi(getenv("SAVAGEWIND_RT_REFL_ACCUM")));
        static const int k_ph[4] = {0, 3, 1, 2};
        int ph = accum ? k_ph[phase++ & 3] : 0;
        static int flat = -1;  // SAVAGEWIND_RT_REFL_FLAT=<0..63>: how far level surfaces' normals go to straight up, in 64ths
        if (flat < 0) flat = getenv("SAVAGEWIND_RT_REFL_FLAT") ? atoi(getenv("SAVAGEWIND_RT_REFL_FLAT")) & 63 : 56;
        int32_t rm = rmode | nview << 8 | flat << 10 | (albedo_next ? 1 << 16 : 0) | rsamp << 17 | (refl_full ? 1 << 19 : 0) |
                     (int32_t)(rframe++ & 7) << 20 | (from_env() || g_settings.rt_opaque ? 0 : 1 << 23) | (refl_wanted() ? 0 : (int32_t)(1u << 31)) | ph << 24 | (accum && was_on ? 1 << 26 : 0) | (getenv("SAVAGEWIND_RT_REFL_NO_OCC") ? 1 << 27 : 0) | (cc_on > 0 && j->cc_use ? 1 << 28 : 0) |
                     (getenv("SAVAGEWIND_RT_REFL_LIFT") ? (atoi(getenv("SAVAGEWIND_RT_REFL_LIFT")) & 3) << 29 : 0);  // (testing: 1 none, 2 30 cm)
        was_on = j->reflect;
        memcpy(&j->rpc[19], &rm, 4);
        memcpy(&j->rpc[22], pm, 64);
        j->rpc[38] = 6000.0f;  // (how far a ray goes)
        j->rpc[39] = cam_far;
        ll_fill(j);
    }
    if (mask) {
        static int sflip = -1;  // (testing) SAVAGEWIND_RT_SUN_FLIP=1: the other way along the light
        if (sflip < 0) sflip = getenv("SAVAGEWIND_RT_SUN_FLIP") != NULL;
        // (a frame whose structure lacks many of the shadow maps' meshes, waiting for the build budget after the table
        //  was made again: rays would reach the sun through what is not built yet, and every shadow went for two or
        //  three frames while walking. Those frames keep the game's own shadows.)
        bool sh_short = sh_wait > sh_tris / 50;
        static uint32_t n_short, was_short;
        if (sh_short) n_short++;
        if (sh_short && !was_short)
            LOG("[rt] sun shadows: the game's own from frame %llu, %llu of %llu shadow map triangles not built yet (%u such frames so far)\n",
                (unsigned long long)cur_frame, (unsigned long long)sh_wait, (unsigned long long)sh_tris, n_short);
        was_short = sh_short;
        j->mw = mask_w, j->mh = mask_h, j->mask_new = mask_made, j->shadows = have_sun && !sh_short;
        // (testing) SAVAGEWIND_RT_AB=<n>: the traced shadows on for n frames, the game's own for the next n, and so
        // on: screenshots of one run a few frames apart show the two on the same scene
        static int ab = -1;
        if (ab < 0) ab = getenv("SAVAGEWIND_RT_AB") ? atoi(getenv("SAVAGEWIND_RT_AB")) : 0;
        if (ab > 0) {
            extern uint64_t framepace_script_frame(uint64_t presented);
            uint64_t sf = framepace_script_frame(cur_frame);
            if ((sf / (uint64_t)ab) & 1) j->shadows = false;
            static int last = -1;
            if (last != (int)j->shadows) LOG("[rt] ab: script frame %llu, traced shadows %s (sun %d)\n", (unsigned long long)sf, j->shadows ? "ON" : "off", have_sun);
            last = j->shadows;
        }
        memcpy(j->spc, j->pc, 88);
        int32_t ms[2] = {(int32_t)mask_w, (int32_t)mask_h};
        memcpy(&j->spc[16], ms, 8);
        // What casts: the meshes of the shadow maps' passes (instance mask 2), which are the game's own choice of
        // casters: it leaves the grass out, and with the scene's meshes casting too every blade shadowed the next
        // one and the meadows went dark and noisy. SAVAGEWIND_RT_CASTERS=3: the scene's as well (mask 1).
        // And of those meshes the faces the game's shadow pass draws: it culls one side, and with both sides casting
        // a room whose shell looks inwards, a shrine, was all in shadow: its ceiling stopped every ray, where the
        // game's map has only the blocks and the characters. Above the low byte, 256: both sides, as until 0.7.3
        // (SAVAGEWIND_RT_CASTERS=258).
        static int casters = -1;
        if (casters < 0) casters = (getenv("SAVAGEWIND_RT_CASTERS") ? atoi(getenv("SAVAGEWIND_RT_CASTERS")) : 2) ^ 256;
        memcpy(&j->spc[19], &casters, 4);
        // How far a caster must be (SAVAGEWIND_RT_TMIN=<cm>:<per mille of the distance from the eye>): the shadow
        // maps' meshes are not always the ones on screen (another level of detail), and a surface just under its
        // caster's version shadows itself
        static int tmin_cm = -1, tmin_pm;
        if (tmin_cm < 0) {
            const char *e = getenv("SAVAGEWIND_RT_TMIN");
            // (50:10 took Link's own shadow off the grass at his feet; 0:0 left rock faces dark with the Original
            //  preset's meshes; 15:4 kept both right on the Plateau)
            tmin_cm = 15, tmin_pm = 4;
            if (e) sscanf(e, "%d:%d", &tmin_cm, &tmin_pm);
        }
        int32_t fl = ((int)flip_y ^ flip) | (tmin_cm & 0xFFF) << 8 | (tmin_pm & 0x7FF) << 20;
        memcpy(&j->spc[18], &fl, 4);
        static int nrays = -1;
        static float cone;
        if (nrays < 0) {
            const char *e = getenv("SAVAGEWIND_RT_SHADOW_RAYS");
            nrays = e && atoi(e) > 0 ? atoi(e) : 6;
            if (nrays > 64) nrays = 64;
            e = getenv("SAVAGEWIND_RT_SUN_SIZE");
            // (the sun's disc is 0.0047 across its radius: shadows that sharp read as hard next to the game's own
            //  soft ones. Four times that, so an edge widens with the distance to what casts it and is seen to.)
            cone = e ? (float)atof(e) : 0.02f;
        }
        float sd[4] = {sflip ? -sun[0] : sun[0], sflip ? -sun[1] : sun[1], sflip ? -sun[2] : sun[2], cone};
        memcpy(&j->spc[24], sd, 16);
        // SAVAGEWIND_RT_SHADOW_ACCUM=0: the filter keeps nothing from a frame to the next, and the rays' pattern stays put
        static int macc = -1;
        static uint32_t mphase;
        if (macc < 0) macc = !(getenv("SAVAGEWIND_RT_SHADOW_ACCUM") && !atoi(getenv("SAVAGEWIND_RT_SHADOW_ACCUM")));
        // Video > Ray tracing samples: the rays a pixel (at once)
        int rays_now = nrays;
        if (!from_env() && !getenv("SAVAGEWIND_RT_SHADOW_RAYS")) rays_now = 1 << samp;
        j->spc[32] = 4000.0f;  // (how far a ray goes)
        j->spc[33] = cam_far;
        int32_t ex[4] = {(int32_t)w, (int32_t)h, shadow_env() == 1 ? 1 : shadow_env() == 4 ? 2 : 0, rays_now | (macc ? (int32_t)(mphase++ & 63) << 8 : 0)};
        memcpy(&j->spc[28], ex, 16);
        memcpy(j->bpc, j->pc, 88);
        static bool traced_before;  // (the history is the last traced frame's: after frames of the game's own, start over)
        int32_t bi[4] = {(int32_t)mask_w, (int32_t)mask_h, (int)flip_y ^ flip, macc && cam_prev && traced_before};
        traced_before = j->shadows;
        memcpy(&j->bpc[16], bi, 16);
        memcpy(&j->bpc[22], pm, 64);
    }
    res[slot] = (Res){.seq = vk_pending_seq(), .frame = cur_frame, .fs = fs, .blas_bytes = bs.accelerationStructureSize,
                      .scratch_bytes = bs.buildScratchSize, .ngeo = mode ? nb : n, .tris = tris, .verts = vcur, .ncam = ncam,
                      .tris_shadow = tris_shadow, .n_built = n_built, .tris_built = tris_built, .n_wait = n_wait,
                      .meshes = n_meshes, .resets = n_resets, .slot = slot, .shot = shot, .used = true, .sun = have_sun, .w = w, .h = h};
    // The reflections are traced here, and again (rtr_reflect_late) if the game draws more into the G-buffer after
    // this: the water goes in after the first deferred passes, and a ray traced here leaves from the lake's bed, not
    // its surface. Not at the composition: by then the game has drawn something else over the normals' target.
    // SAVAGEWIND_RT_REFL_LATE=0: here only.
    static int late = -1;
    if (late < 0) late = !(getenv("SAVAGEWIND_RT_REFL_LATE") && !atoi(getenv("SAVAGEWIND_RT_REFL_LATE")));
    flush_ninst = ninst;
    j->fill = cur_frame - late_frame > 2;  // (filled when the reflections are traced again, if they were the frame before)
    // (and not traced here when they were traced again the frame before: that trace overwrites this one before anything
    //  reads it, and the game draws its characters and water after the flush every frame. A frame without the late
    //  draws keeps the image of the frame before.)
    j->defer = late && cur_frame - late_frame == 1;
    if (cc_on > 0) {
        j->fresh = fresh, j->n_fresh = n_fresh, j->cc_all = cc_all;
        fresh = NULL, n_fresh = fresh_cap = 0, cc_all = false;
    }
    if (j->refl_on) {
        late_job = *j;
        late_job.defer = false;
        late_pending = late;
        hist_pending = true;
    }
    idx_seq[ring] = vk_pending_seq();
    ngeo = 0;
    cpu_ns_log += cpu_ns + (SDL_GetTicksNS() - cpu_t0);
    cpu_ns = 0;
    vk_full_barrier(cb);
    rec_custom(flush_rec, j);
    vk_full_barrier(cb);
}
