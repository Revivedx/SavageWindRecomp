// Shared state of the Vulkan command executor (exec.c) and the modules it is being split into.
//
// exec.c stays the command-list interpreter and owns the state below; an extracted module includes this header and
// reads the state directly or calls the entry points declared here as they move. This first header exposes only the
// state every later module needs.
#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../shaders.h"
#include "../vk.h"

// (an environment switch read once: the debug logs that would otherwise call getenv per command)
#define ENV_ONCE(name) ({ static int env_once_ = -1; if (env_once_ < 0) env_once_ = getenv(name) != NULL; env_once_; })

// The render targets bound by the command list (begin_pass reads them).
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;

// What the last commands bound: the game's NVN state, written by exec_list and read by draws, passes, clears and
// copies.
typedef struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    float line_width;
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8];
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    uint32_t restart_index;
    bool depth_clamp;
    bool rasterizer_discard;  // nvnCommandBufferSetRasterizerDiscard: draw() skips draws (no transform feedback here)
    uint64_t copy_row_stride, copy_image_stride;
} ExecState;

// The render pass in progress (begin_pass to vk_end_pass): what it draws into, and what its draws did so far.
typedef struct {
    bool open;   // a pass is begun in the command buffer
    bool void_;  // it has nothing to draw into: not begun, its draws and clears skipped (begin_pass)
    bool out;    // it draws into the game's final image (RS_OUT: the HUD and menus draw there)
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples, w, h;
    float sx, sy;
    int mvec;
    uint64_t key;
    uint8_t detached;
    uint64_t serial;       // passes begun
    bool frag_only;        // it began behind a fragment-only barrier (SAVAGEWIND_VK_BARRIER_FRAG)
    bool vs_reads_next;    // the pass about to begin has a draw whose vertex stage reads textures / memory
    bool ds_written;       // a draw of it wrote depth or stencil
    uint8_t color_written;   // the color targets (bits) a draw of it wrote
    uint8_t color_unsynced;  // the color targets drawn or cleared since it began or its last feedback barrier
    uint8_t feedback;        // the color targets (bits) it began with a feedback loop enabled
    TexBackend *fbl[8];      // (g_vk.feedback_layout) its targets moved to ATTACHMENT_FEEDBACK_LOOP_OPTIMAL
    int nfbl;
    TexBackend *block[8];    // its targets drawn through a view of a compressed image's blocks (vk_block_flush)
    int nblock;
    NvnTexture *linear[8];   // its linear color targets (begin_pass), with their views
    NvnTextureView linear_view[8];
    bool linear_has_view[8];
    int nlinear;
    uint64_t fs;             // the fragment shader of the draw it began with
    TexBackend *twin;        // (it draws into the shadow copy: its twin made again after it)
    NvnTexture *dbg[8];      // (debug frame) its color targets
    int dbg_n, dbg_draws;
} ExecPass;

// Feedback loops (a draw sampling a target its pass writes): the draw being resolved, the snapshots taken of targets
// this frame, and the color slots the open pass leaves detached.
typedef struct {
    bool draw;               // the current draw samples a target it writes (its pipeline allows the loop)
    NvnTexture *tex[4];      // its feedback views (resolve_feedback), read by texture_info and the pipeline key
    VkImageView view[4];
    bool any_type[4];        // the view fits every lookup type (a restricted view of the image itself)
    int n;
    NvnTexture *snap_tex[8];
    TexBackend *snap_be[8];  // (the image snap_tex had when the snapshot was taken: compared, never followed)
    bool snap_ok[8];
    const char *snap_why[8];
    uint64_t snap_wpass[8];  // (the pass the latest write into the slot's target was in, since its snapshot; 0: none)
    uint8_t snap_mask;
    bool snap_cleared[8];    // (the slot's target itself was cleared since its snapshot: its contents are another thing's)
    bool det_no_next;        // (a clear begins this pass: everything attached)
    uint8_t det_written;     // color slots the open pass drew into or cleared
    uint8_t det_draw;        // (during resolve_feedback) the slots the draw's pass leaves out: not attachments then
} ExecFeedback;

// What the next pass barrier must cover, and the submission in progress: what was recorded since the last barrier
// and since the last submit.
typedef struct {
    bool other;
    VkImage img[64];
    VkImageAspectFlags aspect[64];
    int n;
    bool vtx_hazard;
    bool after_dispatch;        // nothing recorded since the last dispatch but its own commands (dispatch_compute)
    uint32_t chunk_draws;       // draws and dispatches recorded since the last submission
    bool chunk_hold;            // a shader that stores to guest memory was recorded since the last submission
} ExecBarrier;

// The draw in progress: what draw_ works out for it and its callees (texture_info, cbuf_info, hud_patch) read or fill.
typedef struct {
    float vp_sx, vp_sy, vp_ox, vp_oy;  // its viewport's scale and offset
    float tex_sc[2][64][2];            // per stage and texture: the scale of the image bound
    uint32_t tex_wh[2][64][2];
    struct { uint32_t gw, gh; float s; } sdw_fix;  // (s 0: it samples no bigger shadow map)
    struct { uint32_t gw, gh; float sx, sy; uint32_t tw, th, aw, ah; } up_fix;  // (sx 0: not such a draw)
    bool fxaa_off;
    bool hud_clip;  // it is a 16:9 layout's pane wholly off a 16:9 screen: not drawn (hud_patch)
    bool hud_cut;   // a pause menu pane across a 16:9 screen's side: cut there, as the console's screen does (hud_patch)
    NvnTexture *capture_tex;  // (the texture a HUD capture's quad shows, fs c94630386244616e: hud_patch)
} ExecDraw;

// Command buffer state a draw recorded last, so a draw records only what differs (see dyn_check).
typedef struct {
    uint64_t epoch;
    VkPipeline pipe;
    VkPipelineLayout layout;
    VkDescriptorSet sets[2];
    uint32_t ndyn, dyn[32];  // dynamic uniform-buffer offsets bound with them
    uint32_t ndyn0;          // ... of which the vertex stage's set's (opt set_bind_one)
    uint32_t dt, dw, dop, sten, cull, front, topo, restart, bias_on;
    uint32_t sten_face[2][8];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float blend[4], bias[3], line_w;
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ibuf;
    VkDeviceSize ioff;
    uint32_t itype;
    VkBuffer vbuf[17];
    VkDeviceSize voff[17];
} ExecDrawCache;

extern ExecState st;
extern ExecDrawCache dc;
extern ExecPass ps;
extern ExecFeedback fbk;
extern ExecBarrier barr;
extern ExecDraw drw;

// Generations that invalidate cached command-buffer state.
extern uint64_t dyn_epoch;
extern int no_dyn_cache;
extern uint64_t key_gen;   // program and pipeline keys
extern uint64_t setc_gen;  // shared descriptor sets of the submission in progress

// (after vk_cmd) a new command buffer or foreign state: nothing is known to be bound.
static inline void dyn_check(void) {
    if (dc.epoch == dyn_epoch) return;
    memset(&dc, 0xFF, sizeof dc);  // matches no value (floats: NaN)
    dc.epoch = dyn_epoch;
}
#define DYN_SAME(field, val) (dc.field == (val) ? true : (dc.field = (val), false))

// Helpers that stay in exec.c and are shared with the modules it is split into.
extern const char *snap_reason;
extern int dl_on;
extern bool g_debug_frame;
void snapshots_invalidate(NvnTexture *t);
void gp_mark(VkCommandBuffer cb, const char *fmt, ...);
void dl_note(const char *fmt, ...);
int rt_kind(uint32_t f);
uint32_t level_extent(uint32_t v, uint32_t lv);
void hc_cpu_wrote(uint64_t addr, uint64_t size);

// The descriptor bindings of one program stage (exec_desc.c, vk_exec_stage_set).
#define MAX_BIND 96

// Transient copies shared by identical consecutive draws (exec.c, copy_dedupe).
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_TINT, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_GMEM, DEDUPE_SLOTS };

// The descriptor-set stats line (exec.c).
extern uint64_t stat_sets, stat_sets_reused;

// ---- entry points of the descriptor path split out of exec.c
VkDescriptorSet vk_exec_stage_set(const VkBindingInfo *binds, const uint8_t *idxs, int nb, bool has_rscale, bool has_tint,
                                  VkDescriptorSetLayout layout, int stage, ShaderInfo *si,
                                  const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                  const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, int *ndyn);

// ---- state exec.c shares with exec_memory.c
// Ranges UpdateUniformBuffer wrote (exec.c uub_note), with the last update's count.
#define UUB_MAX 64
typedef struct { uint64_t lo, hi, serial; } UubEntry;
extern UubEntry uubt[UUB_MAX];
extern int nuub;
extern uint64_t uub_serial;

// A linear render target's readback (exec.c): what the guest-memory snapshot asks about.
typedef struct { uint64_t addr, size, hash, serial; int pending; } LinearMem;
extern LinearMem linear_mem[64];
extern int nlinear_mem;
extern pthread_mutex_t readback_lock;

// A constant-buffer descriptor, clipped to the device's uniform-buffer range.
static inline VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

// The bytes cbuf_info copies of constant buffer k (k >= 3) bound to the range r (r.addr set).
static inline uint64_t cbuf_copy_size(const ShaderInfo *si, int k, Range r) {
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    if (size > r.size && r.size) size = r.size;
    if (size < 16) size = 16;
    return size;
}

// A compute dispatch's constant buffers, copied (exec.c gsnap_cs_prepare); the address the shader is given for each.
typedef struct { uint64_t addr[16]; uint64_t saddr[16]; VkDescriptorBufferInfo bi; } ExecGsnapCs;
extern ExecGsnapCs gsnap_cs;

// ---- helpers the descriptor path calls (exec.c, exec_memory.c)
bool vk_exec_cbuf_patch(int stage, int k, uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out);
bool ubo_direct(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out);
#ifdef _WIN32
void vk_exec_gmem_stage_prepare(int stage, ShaderInfo *si);
void vk_gmem_sparse_submit(void);  // (sparse heap) before a submission: the pieces its list uses bound
void vk_gmem_mirror_copy(void);    // (g_vk.heap_mirror) ... and what it reads of them copied over, in its upload commands
#else
static inline void vk_exec_gmem_stage_prepare(int stage, ShaderInfo *si) { (void)stage; (void)si; }
static inline void vk_gmem_sparse_submit(void) {}
static inline void vk_gmem_mirror_copy(void) {}
#endif
int vk_cpu_opts(void);
VkSpan guest_copy(uint64_t addr, uint64_t size);
VkSpan copy_dedupe_in(int slot, const void *data, uint64_t size, uint64_t alloc, uint64_t align);
VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align);
VkDescriptorBufferInfo gmem_info(void);
VkDescriptorBufferInfo gmem_info_hi(void);
VkDescriptorBufferInfo gsnap_info(int stage);
void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]);
void vk_exec_desc_reset(void);

// ---- (opt set_reuse) what exec_desc.c's set memo uses of exec.c
extern uint64_t gcopy_last_mask;
extern uint64_t sbuf_gen[6];
extern uint64_t stat_sr_calls, stat_sr_sets, stat_sr_kept, stat_sr_made;
bool vk_exec_hud_quiet(void);

// ---- what exec_memory.c uses of exec.c
extern uint64_t submit_seq;
extern uint64_t vbuf_gen, ubuf_gen[6];
extern uint64_t gcopy_gen;
extern uint64_t stat_gw_waits, stat_gw_holds, stat_ubo_direct;
extern bool hc_all_stale;
extern uint64_t gmem_size;
extern bool gmem_sparse;
extern VkBuffer gmem_buf;   // (opt set_reuse, exec_desc.c: the heap import a memo was made with)
extern bool gmem_two_imports;  // (vk_translator_setup) the heap is imported in two pieces, split at maxwell_gmem_split_at
extern bool gmem_mapped;
extern int ubo_direct_on;
extern VkSemaphore gmem_sparse_timeline;
extern uint64_t gmem_sparse_bind_seq;
extern int profd;
extern uint64_t prof_heap_range_checks, prof_heap_range_cached, prof_heap_range_check_ns;
uint64_t hash_words(uint64_t h, const void *p, size_t n);
void guest_copy_flush(void);
bool gpu_overlap(void);
uint64_t renderer_present_count(void);

// ---- entry points of the memory module split out of exec.c
int gsnap_mode(void);
void gsnap_cs_prepare(const ShaderInfo *si);
bool gsnap_cs_w_plan(const ShaderInfo *si);
void gsnap_cs_finish(VkCommandBuffer cb);
bool gsnap_cs_check_on(void);
void gsnap_cs_check_copy(VkCommandBuffer cb);
void gsnap_cs_check_inplace(VkCommandBuffer cb);
void gsnap_cs_check_report(void);
bool guest_fetch(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off);
bool gmem_vertex_cut(VkBuffer buf, VkDeviceSize off, uint64_t size);  // (RADV: a stream it would cut short, #1884)
bool gmem_index_hi(VkBuffer *buf, VkDeviceSize *off, uint64_t size);  // (MoltenVK: an index offset past 4 GB, #1832)
void gw_check(const uint32_t cbufs[6], bool vertices, uint64_t iaddr, uint64_t isize);
void gw_note(int stage);
bool gw_ubo_direct(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out);
extern uint32_t gw_gen;
void hc_free(void);
void hc_list_begin(void);
void race_probe_note(uint64_t addr, uint64_t size, bool index);
void race_probe_check(uint64_t seq);
void race_probe_submit(uint64_t seq);
void ubo_check_submit(uint64_t seq);
void ubo_check_done(bool report);
void vdyn_check(uint64_t seq);
void vdyn_reset(void);
void vk_mem_reset(void);
