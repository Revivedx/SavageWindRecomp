// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <SDL3/SDL.h>
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#include <fcntl.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "actor_draws.h"
#include "cascade_blend.h"
#include "contact.h"
#include "../../ui_layout.h"
#ifdef _WIN32
#define NOUSER
#include <windows.h>
#endif

#include "../../benchopt.h"
#include "../../kernel.h"
#include "../../control.h"
#include "../../prof.h"
#include "../../platform.h"
#include "../precompile.h"
#include "shaders.h"
#include "vk.h"
#include "exec/internal.h"
#include "exec_feedback.h"
#include "bloom_scale.h"
#include "cube_pace.h"
#include "exec_copy.h"
#include "pipe_left.h"
#include "vram.h"
#include "fsr3.h"
#include "fsr_api.h"
#include "mvec.h"
#include "tex_async.h"
#include "readback_wait.h"
#include "raytrace.h"
#include "xess.h"
#include "../output_scale.h"
#include "record.h"
#include "dummy_depth.h"
#include "../renderer.h"
#include "../../settings.h"
#include "../../color_grade.h"
#include "../../colour_vision.h"
#include "../output_scale.h"
#include "framegen.h"
#include "dlss.h"
#include "../output_scale.h"
#include "../../game_sites.h"
#include "../../framepace.h"
#include "../../game_place.h"
#include "../../services/fs_layout.h"
#include "../../perfcount.h"
#include "../hud_scale.h"
#include "../shader_archive.h"

static uint64_t stat_build_waits;  // draws that waited for their pipeline (draw_must_happen)
static uint64_t stat_links_now;    // pipelines linked on the render thread within the frame's budget (link_now)
static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
static uint64_t draws_total;  // (every draw since the start, never reset: vk_draw_total)
uint64_t vk_draw_total(void) { return draws_total; }  // (device.c boot_held: how much the game draws a frame)
uint64_t stat_gw_waits, stat_gw_holds;  // draws / dispatches that waited for a storing shader; lists held (gw_check)
static uint64_t stat_uub, stat_uub_same, stat_gcopy_hit, stat_gcopy_miss, stat_gcopy_bytes;  // UpdateUniformBuffer; guest_copy cache
uint64_t stat_ubo_direct;  // constant buffers bound in place (ubo_direct)
static uint64_t stat_chain_barriers;
static uint64_t stat_disp_free;  // dispatches recorded with no barrier before them (opt disp_free)
// (opt set_reuse) draw stage sets made with the switch on; of them, those that were the last set of their stage as it
// was; bindings kept from the last set / made again (constant buffers, the scale table and tint)
uint64_t stat_sr_calls, stat_sr_sets, stat_sr_kept, stat_sr_made;
static uint64_t stat_feedback_live;  // depth attachments sampled as they are (read-only feedback, no copy)
static uint64_t stat_feedback_loops, stat_feedback_barriers;  // draws sampling a target they write, in a feedback loop
static uint64_t stat_clear_folds;  // clears that became their pass's load op (clear_fold_on)
static uint64_t stat_twin_kept, stat_twin_copied;  // compute depth twins up to date already / copied again (opt twin_gen)
static uint8_t pass_color_unsynced_other;  // those of ps.color_unsynced written by a clear or a draw that is no feedback loop (opt fb_barrier 2)
// (opt fb_barrier 3) BOTW's terrain (fs 50fc37edcd79cf02, ~240 draws a frame in the open world) reads G-buffer target 0
// at its own pixel only to OR a constant into its G channel: G = G | K, K its c6 word at 0x208 (the same for a run of
// draws of one material). Draws that OR the same K need no barrier between them: a draw that reads the value from
// before the previous one's write still writes what it would have, G | K | K = G | K. The feedback writes since the
// last barrier: fb_or_state 0 none, 1 | K << 8 only terrain draws ORing K, 2 anything else. fb_or_draw: the draw's own.
static uint64_t fb_or_state, fb_or_draw;
// A clear that is the first command of its pass and covers the whole render area is recorded as the attachment's load op
// (CLEAR) instead of a LOAD followed by vkCmdClearAttachments: the target is not read just to be overwritten.
// clear() offers it (want, the value) and begin_pass() takes what it can (c, d, s: the aspects it folded).
typedef struct PassClearFold {
    bool     want;
    bool     c, d, s;
    int      idx;
    float    val[4];
    float    dval;
    uint32_t sval;
} PassClearFold;
static PassClearFold clear_fold;
static bool clear_fold_on(void) {  // SAVAGEWIND_VK_NO_CLEAR_FOLD=1: every clear is a vkCmdClearAttachments, as before
    static int v = -1;
    if (v < 0) { v = getenv("SAVAGEWIND_VK_NO_CLEAR_FOLD") == NULL; LOG("[vk] clears folded into the load op: %s\n", v ? "on" : "off"); }
    return v;
}
// ---- (opt cascade_clear_all) A layered depth image whose layers are cleared one at a time, a pass each: BOTW's three
// 2048x2048 D16 shadow cascades (High), one layer by vkCmdClearAttachments and two by load-op CLEAR, ~0.11 ms each on
// the Steam Deck. RADV fast-clears depth (HTILE) only when the clear covers every layer of the image
// (radv_meta_clear.c radv_is_clear_rect_full, radv_image_view.c radv_image_view_can_fast_clear), so each of these is a
// slow full write. Instead, at the first layer's clear the whole image is cleared with vkCmdClearDepthStencilImage over
// all its layers (radv_cmd_clear_image tries radv_fast_clear_range on such a range first: one HTILE clear, ~0.01 ms),
// and the other layers' own clears that follow are skipped (load op LOAD, no vkCmdClearAttachments) where they come in
// the same chain of passes into the image, with the same value, nothing written into the layer in between (a clear of
// part of it, or another value: it is cleared again, as before - a fallback). The chain is depth-only passes into the
// image, one after another; anything else ends it: another pass, a dispatch, a copy (every such path ends the open pass
// first, vk_end_pass), a draw sampling the image, a draw into a layer cleared early before its own clear (its depth
// test reads that layer), the frame's end. Those layers lost their old contents at the first clear, so the image is
// cleared whole only where the last two frames each had the plain pattern in one chain: every layer cleared once, by a
// clear of the whole layer, before anything drew into it or sampled the image, all with one value (the history below;
// RADV's TC-compatible HTILE fast-clears only 0 and 1, other values are left alone). A chain that ends with a layer
// cleared early whose own clear has not come is counted ("broken": that frame may differ where that layer is read
// before the game clears it) and logged, and the image is held off for 600 frames (for good after three). State on the
// render thread; a flip of the switch drops all of it.
enum { CCA_NORMAL, CCA_SKIP, CCA_WHOLE };
typedef struct { const TexBackend *b; uint64_t serial, good_frame, hold_until; uint32_t streak, misses; } CcaHist;
static struct {
    int opt;               // the switch's value the state below was made under
    bool chain;            // a chain of passes into one image is in progress
    bool benign_end;       // (begin_pass, vk_submit_extra, clear) the open pass ends with no other work after it
    const TexBackend *b;   // the chain's image (compared, and dereferenced only while one of its passes is open)
    VkImage image;
    uint64_t serial, frame;
    uint32_t w, h, layers;
    uint32_t all, seen;    // its layers; those whose own whole-layer clear came in this chain
    bool mixed;            // a layer cleared twice, or another value: not the plain pattern
    bool dirty;            // a layer drawn into before its own clear (its old contents read by the depth test)
    bool whole;            // the image was cleared whole in this chain
    float dval, wdval;     // the chain's first clear value; the whole clear's
    uint32_t spec;         // layers the whole clear cleared whose own clear has not come yet
    uint32_t pending;      // ... of them, not drawn into since: their own clear (the same value) is skipped
    uint32_t touched;      // layers drawn into (or cleared in part) in this chain: never cleared early
    int layer;             // the layer the open pass draws into (-1: no pass of the chain is open)
    uint64_t addr, end;    // the guest storage of the render target (a sampled texture there is the image)
    CcaHist hist[4];
    int nhist;
} cca = {.layer = -1};
static uint64_t stat_cca_all, stat_cca_skip, stat_cca_fallback, stat_cca_broken;
static void cca_end(const char *why);
// (debugging) SAVAGEWIND_FB_TRACE=1: in the frame a gpuprof capture records, a log line for each pass and for each draw
// of a pass with a feedback loop: its shaders, depth and blend state, scissor, and for a feedback draw whether the
// target had been written since the last barrier (by any draw: bit 0; by another draw or a clear: bit 1), whether a
// barrier was recorded (4) or the pass restarted (8)
static uint8_t fbt_need;
extern bool g_gpuprof_frame;
static bool fbt_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_FB_TRACE") != NULL;
    return on && g_gpuprof_frame;
}
static uint64_t stat_upload_bytes;
// PC_UPLOAD_BYTES not added to perfcount yet: added once a frame (vk_prof_frame), not for each span. A locked add on x86
// waits for the stores before it to drain, the write-combined copy into the ring just made among them, so the add in
// vk_transient made each constant-buffer copy wait for the one before to leave for the GPU: 331 of vk_transient's 365
// samples sat on it, ~4.5% of the render thread at the Castle (plain build, 1080p).
static uint64_t upload_unflushed;
uint64_t stat_sets, stat_sets_reused;  // descriptor sets asked for / shared with an identical one
static struct { NvnTexture *t; TexBackend *img; float sx, sy; } scene_up;
static NvnTexture *scene_depth;
// The scene's depth targets by size, as drawn in the frame `frame` (renderer_present_count): with the game's dynamic
// resolution the scene has a target of its own per size, and a frame whose world camera wasn't found (cam_best) still
// finds the depth of the scene's size here (DLSS / XeSS: dlss_scene; #1346)
static struct { NvnTexture *t; uint32_t w, h; uint64_t frame; } scene_depths[4];
// SAVAGEWIND_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
static uint64_t prof_program, prof_render_prep, prof_indices, prof_vertex_bind;
static uint64_t prof_index_direct, prof_index_copy, prof_vertex_direct, prof_vertex_copy;
static uint64_t prof_feedback_resolve, prof_scene_post, prof_snapshots, prof_gw_check, prof_begin_pass;
uint64_t prof_heap_range_checks, prof_heap_range_cached, prof_heap_range_check_ns;
static VkQueryPool prof_qp;
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits;  // (profiling) never reset: hitch log
static uint64_t cum_xwait;  // (profiling) the part of cum_wait spent inside backend_execute
static __thread bool in_execute;  // (this thread is in backend_execute)
static uint32_t prof_end_line[4096];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
uint64_t prof_view_unlisted;  // textures.c vk_view_format: a view format outside the image's list (its own instead)
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
// The per-draw timers (draw, pre, key, dyn, sets, tex, vtx) cost ~0.3 us a draw themselves: SAVAGEWIND_VK_PROF=2
// keeps only the whole-list ones (exec, submit, gpu), for timing the draw path itself.
int profd;
#define PROFD_T0() uint64_t prof_t0_ = profd ? SDL_GetTicksNS() : 0
#define PROFD_ADD(v) do { if (profd) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static uint64_t cum_draws;  // draws so far (vk_pso_wait_needed)
// The profiler's draw-path timers (runtime/prof.h): stamps taken only while a capture runs, the time between two of them
// added up per frame under a name ("/" nests it under the one before it in the report)
#define PZ_NOW() (prof_enabled() ? prof_zone_begin(NULL) : (ProfZone){0})
#define PZ_SPAN(name, a, b) do { \
    static ProfSite pz_site_ = {name, 0}; \
    ProfZone pz_a_ = (a), pz_b_ = (b); \
    if (pz_a_.t0 && pz_b_.t0 && pz_a_.gen == pz_b_.gen) \
        prof_acc_add_gen(pz_a_.gen, &pz_site_, pz_b_.t0 - pz_a_.t0); \
} while (0)

// Command buffer state draw_ recorded last, so a draw records only what differs (one draw set ~20 pieces of state;
// the open world has ~5000 draws a frame). dyn_epoch changes with each command buffer begun and wherever other code
// binds a graphics pipeline or sets this state (vk_dyn_forget). SAVAGEWIND_VK_NO_DYN_CACHE=1: everything every draw.
uint64_t dyn_epoch = 1;
int no_dyn_cache = -1;
ExecDrawCache dc;
ExecPass ps = {.sx = 1, .sy = 1, .samples = 1, .mvec = -1};
ExecFeedback fbk;
ExecBarrier barr = {.other = true, .vtx_hazard = true};
ExecDraw drw = {.vp_sx = 1, .vp_sy = 1};
void vk_dyn_forget(void) { dyn_epoch++; }
// Bumped by every command that changes what goes into the program and pipeline keys (exec_list) and by passes
// (begin_pass): while it stays, a draw takes the last draw's program and pipeline without building and comparing the
// keys (~1.4 KB a draw). SAVAGEWIND_VK_NO_KEY_GEN=1: keys every draw.
uint64_t key_gen = 1;
uint64_t setc_gen;  // bumped to drop the shared descriptor sets (set_finish) of the submission in progress
static _Atomic int stat_compiles;  // programs and pipelines built where first needed
static _Atomic int stat_warm;      // ... found built: by the pre-warm (pso_init) or for other programs with the same stages
static _Atomic int stat_whole_hit, stat_whole_queued, stat_whole_built, stat_whole_failed;  // (pipe_whole)
static void pso_init(void);
static _Atomic uint64_t prof_c_tr, prof_c_prog, prof_c_pipe, prof_c_comp, prof_c_ntr, prof_c_nprog, prof_c_npipe;  // (VK_PROF) compile ns / counts
static uint64_t op_counts[CMD_COUNT];
bool g_debug_frame;
static char stats_text[2048];
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
#define SUBS 32  // (several a frame: long command lists go to the GPU in pieces, see begin_pass)
typedef struct {
    VkCommandBuffer main, upload;
    bool main_begun, upload_begun, ts;  // ts: GPU timestamps written (profiling)
    uint64_t seq;
    VkDescriptorPool pools[64];  // (BOTW 1.8.2 records thousands of draws into one submission)
    int npools, cur_pool;
} Sub;
static Sub subs[SUBS];
static int cur_sub;
uint64_t submit_seq;  // last submitted
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
VkSemaphore gmem_sparse_timeline;
uint64_t gmem_sparse_bind_seq;
static uint64_t deferred_seq;  // (seq_lock; renderer_wait_seq, GPU_OVERLAP) a fence the game was told is done whose
                               // submission wasn't waited for
static uint64_t oneshot_seq;   // (seq_lock) the latest submission with a one-off readback: a wait on it is never deferred

static pthread_mutex_t gpu_mutex;
static pthread_once_t gpu_mutex_once = PTHREAD_ONCE_INIT;
static void gpu_mutex_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&gpu_mutex, &a);
    pthread_mutexattr_destroy(&a);
}
void gpu_lock(void) { pthread_once(&gpu_mutex_once, gpu_mutex_init); pthread_mutex_lock(&gpu_mutex); }
void gpu_unlock(void) { pthread_mutex_unlock(&gpu_mutex); }

static void readbacks_apply(void);
bool hc_all_stale;  // a shader stored to guest memory where gw_note could not tell: the next list copies all geometry
uint64_t vk_completed_seq(void) {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v);
    return v;
}

void vk_wait_seq(uint64_t seq) {
    if (!seq) return;
    if (seq > rec_submitted()) {  // not handed to the driver yet (record.c): the recorder first
        pthread_mutex_lock(&seq_lock);
        uint64_t queued = submit_seq;
        pthread_mutex_unlock(&seq_lock);
        rec_wait_submitted(seq < queued ? seq : queued);
    }
    // (NVIDIA's vkWaitSemaphores is not cheap even for a value already reached: ~6% of the submission thread went
    // there in the open world, recycling submission slots whose work had long finished)
    if (vk_completed_seq() >= seq) { readbacks_apply(); return; }
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r;
    {
        SW_ZONE("gpu_wait");
        r = vkWaitSemaphores(g_vk.dev, &wi, 10ull * 1000000000ull);
    }
    stat_wait_ns += SDL_GetTicksNS() - t0;
    cum_wait += SDL_GetTicksNS() - t0;
    perfcount_add(PC_GPU_WAIT_NS, SDL_GetTicksNS() - t0);
    if (in_execute) cum_xwait += SDL_GetTicksNS() - t0;
    if (r == VK_TIMEOUT) LOG("[vk] GPU did not finish submission %llu within 10 s (device lost?)\n", (unsigned long long)seq);
    else if (r != VK_SUCCESS) {
        extern void vk_devlost_dump(void);
        vk_devlost_dump();
        vk_device_fault_report();
        FATAL("vkWaitSemaphores: %d (device lost)\n", r);
    }
    readbacks_apply();  // (the CPU may read linear render targets after any wait)
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }

uint64_t renderer_present_count(void);
static void gp_collect(bool block);
static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        vk_wait_seq(s->seq);
        if (s->ts) {  // (profiling) GPU time of that submission
            uint64_t t[2];
            if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 2, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
                prof_gpu += (uint64_t)((double)(t[1] - t[0]) * g_vk.props.limits.timestampPeriod);
            s->ts = false;
        }
        gp_collect(false);  // (the profiler: that submission's GPU time, and any older)
        for (int i = 0; i < s->npools; i++) vkResetDescriptorPool(g_vk.dev, s->pools[i], 0);
        s->cur_pool = 0;
        s->seq = submit_seq + 1;
        s->main_begun = s->upload_begun = false;
    }
    return s;
}

static void begin_cb(VkCommandBuffer *cb, bool *begun) {  // (the buffers: allocated once, vk_exec_init)
    if (*begun) return;
    rec_BeginCommandBuffer(*cb);
    *begun = true;
}

static void gp_begin(VkCommandBuffer cb);
VkCommandBuffer vk_cmd(void) {
    Sub *s = sub();
    if (!s->main_begun) {
        begin_cb(&s->main, &s->main_begun);
        dyn_epoch++;
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        if (prof && prof_qp) {
            rec_CmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 2, 2);
            rec_CmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, prof_qp, (uint32_t)cur_sub * 2);
            s->ts = true;
        }
        gp_begin(s->main);
    }
    return s->main;
}

VkCommandBuffer vk_upload_cmd(void) {
    Sub *s = sub();
    begin_cb(&s->upload, &s->upload_begun);
    return s->upload;
}

// Since the last full barrier only render passes wrote (copies, dispatches, uploads and guest memory stores come
// after a full barrier, which sets barr.other), and these were their targets. The next pass's barrier then names
// those images instead of all memory: on AMD a global barrier after attachment writes also writes back and
// invalidates the whole L2, as the driver can't tell the writes were coherent with it (RADV: radv_src_access_flush
// adds AC_BARRIER_INV_L2 without an image), an image barrier doesn't (radv_image_is_l2_coherent).
// SAVAGEWIND_VK_FULL_PASS_BARRIER=1: a full barrier before every pass, as before.

void vk_pass_barrier_forget(void) { barr.other = true; }

// Pass barriers (begin_pass, SAVAGEWIND_VK_BARRIER_FRAG): GPU work outside passes (copies, dispatches, clears; each
// preceded by a full barrier, below) or a draw that stores to memory may have written what a later pass's vertex stage
// reads (vertex data, instance data a compute shader culled): the next pass begins behind a full barrier then.
void vk_full_barrier(VkCommandBuffer cb) {
    barr.vtx_hazard = true;  // (begin_pass clears it after its own)
    barr.after_dispatch = false;
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    // (the recorder thread records straight into the command buffer: queuing from it would deadlock; FSR 3's
    // fsr3_run and XeSS's xess_run reach this through the libraries they dispatch)
    if (rec_on_recorder()) vkCmdPipelineBarrier2(cb, &di);
    else rec_CmdPipelineBarrier2(cb, &di);
    barr.other = true;  // (what follows may write anything)
    barr.n = 0;
}

static void pass_barrier(VkCommandBuffer cb) {
    static int full = -1;
    if (full < 0) full = getenv("SAVAGEWIND_VK_FULL_PASS_BARRIER") != NULL;
    if (full || barr.other) {
        vk_full_barrier(cb);
        barr.other = false;  // (a pass follows)
        return;
    }
    VkImageMemoryBarrier2 ib[64];
    for (int i = 0; i < barr.n; i++) {
        bool ds = barr.aspect[i] & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        ib[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .srcAccessMask = ds ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .image = barr.img[i],
                                        .subresourceRange = {barr.aspect[i], 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    }
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};  // (execution only: reads before writes)
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb,
                           .imageMemoryBarrierCount = (uint32_t)barr.n, .pImageMemoryBarriers = ib};
    rec_CmdPipelineBarrier2(cb, &di);
    barr.n = 0;
}

static void pass_barrier_note(TexBackend *b) {  // a target of the pass begun
    if (!b || !b->image) return;
    for (int i = 0; i < barr.n; i++) if (barr.img[i] == b->image) return;
    if (barr.n == 64) { barr.other = true; return; }
    barr.img[barr.n] = b->image;
    barr.aspect[barr.n++] = b->aspect ? b->aspect : VK_IMAGE_ASPECT_COLOR_BIT;
}

static void ring_retire(void);

// ---- SAVAGEWIND_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row = the work since the previous mark.
bool g_gpuprof_frame;
// ---- GPU time per pass, in the profiler's capture (runtime/prof.h)
// While a capture runs a timestamp (ALL_COMMANDS: after everything before it) is written at the start of each submission,
// pass, dispatch and copy; a row = the GPU work from one timestamp to the next, named by what starts it. Each finished
// submission's rows are written as GPU events (tools/swprof.py shows them as the thread "gpu"), placed on the CPU clock by
// VK_EXT_calibrated_timestamps, with the idle time between submissions as a row of its own.
#define GPQ 2048  // timestamps a submission can hold (a long command list ends the submission earlier anyway)
typedef struct {
    uint32_t n, gen;
    bool started;
    uint64_t frame, seq, submit_ticks;
    uint32_t site[GPQ], draws[GPQ];
} GpSub;
static GpSub gp_sub[SUBS];
static VkQueryPool gp_qp;  // (the one frame of SAVAGEWIND_GPUPROF_AT)
static VkQueryPool gpp_qp;  // (the profiler's capture: GPQ timestamps for each submission)
static int gp_n;
#define GP_MAX 4096  // (an open-world frame has ~1500 marks)
static char gp_label[GP_MAX][112];
static uint32_t gp_draws[GP_MAX];
static bool gp_failed;
// SAVAGEWIND_GPUPROF_DRAWS=1: in that frame also a timestamp after every draw (and at every mark, so a pass's setup is
// not its first draw's), reported per fragment shader and per vertex + fragment pair (vk_gpuprof_report). A draw's row
// is the GPU time from the previous timestamp to its own: draws that overlap share it out roughly, the total is right.
#define GPD_MAX 32768
static VkQueryPool gpd_qp;
static int gpd_n, gpd_on = -1;
static struct { uint64_t fs, vs; } gpd_rec[GPD_MAX];  // fs: the fragment shader hash ([draw], save_glsl), 0: a mark
static void gpd_stamp(VkCommandBuffer cb, uint64_t fs, uint64_t vs) {
    if (gpd_on < 0) gpd_on = getenv("SAVAGEWIND_GPUPROF_DRAWS") != NULL;
    if (!gpd_on || !gpd_qp || !g_gpuprof_frame || gpd_n >= GPD_MAX) return;
    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gpd_qp, (uint32_t)gpd_n);
    gpd_rec[gpd_n].fs = fs, gpd_rec[gpd_n].vs = vs;
    gpd_n++;
}
static uint8_t gp_fifo[SUBS];  // submissions with timestamps not read yet, oldest first
static unsigned gp_head, gp_tail;
static uint64_t gp_prev_end;  // CPU ticks where the GPU finished its last read submission (0: none in this capture)
static uint32_t gp_prev_gen;
// SAVAGEWIND_VK_DEVLOST_TRACE=1: the last 64 GPU operations, dumped on device loss (with SAVAGEWIND_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
static char dl_ring[64][128];
static unsigned dl_n;
int dl_on = -1;
void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("SAVAGEWIND_VK_DEVLOST_TRACE") ? atoi(getenv("SAVAGEWIND_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dl_ring[dl_n++ & 63], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
void vk_devlost_dump(void) {
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 64 ? dl_n - 64 : 0; i < dl_n; i++) LOG("[vk]   %s\n", dl_ring[i & 63]);
}
static bool gp_ready(void) {
    if (gpp_qp) return true;
    if (gp_failed) return false;
    VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                .queryCount = SUBS * GPQ};
    if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gpp_qp) != VK_SUCCESS) { gp_failed = true; gpp_qp = VK_NULL_HANDLE; }
    return gpp_qp != VK_NULL_HANDLE;
}
// ---- GPU checkpoints (VK_NV_device_diagnostic_checkpoints, NVIDIA): a marker at each pass, dispatch and post step, so
// that after a device loss the log says which of them the GPU had begun and finished (#252, #307: "address write
// invalid" and nothing else to go on). The marker is the count of marks made: a record is still in the ring while fewer
// than CK_N marks came after it. Records hold numbers only, written out by the report (text for ~200 marks a frame cost
// ~0.2 ms of the render thread). SAVAGEWIND_VK_CHECKPOINTS=0 (device.c): none.
#define CK_N 4096
typedef struct { const char *what; uint32_t a, b, c, d, e; uint64_t code; } CkRec;  // what: "pass", "dispatch", a post shader
static CkRec ck_rec[CK_N];
static uint32_t ck_n;
static void ck_mark(VkCommandBuffer cb, const char *what, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint64_t code) {
    if (!g_vk.nv_checkpoints) return;
    uint32_t n = ++ck_n;
    ck_rec[n & (CK_N - 1)] = (CkRec){what, a, b, c, d, e, code};
    rec_CmdSetCheckpointNV(cb, (const void *)(uintptr_t)n);
}
void vk_checkpoints_report(void) {  // (device.c vk_device_fault_report, after the loss)
    if (!g_vk.nv_checkpoints) return;
    PFN_vkGetQueueCheckpointDataNV get = (PFN_vkGetQueueCheckpointDataNV)vkGetDeviceProcAddr(g_vk.dev, "vkGetQueueCheckpointDataNV");
    if (!get) return;
    VkQueue qs[2] = {g_vk.queue, g_vk.present_queue};
    for (int q = 0; q < (g_vk.present_queue != g_vk.queue ? 2 : 1); q++) {
        uint32_t n = 0;
        get(qs[q], &n, NULL);
        VkCheckpointDataNV d[16];
        if (n > 16) n = 16;
        for (uint32_t i = 0; i < n; i++) d[i] = (VkCheckpointDataNV){.sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV};
        get(qs[q], &n, d);
        LOG("[vk] GPU checkpoints of the %s queue (%u marks made in all):\n", q ? "present" : "game", ck_n);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t m = (uint32_t)(uintptr_t)d[i].pCheckpointMarker;
            const char *stage = d[i].stage == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT ? "begun" :
                                d[i].stage == VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT ? "finished" : "reached";
            const CkRec *r = m && ck_n - m < CK_N ? &ck_rec[m & (CK_N - 1)] : NULL;
            if (!r) LOG("[vk]   %s mark %u (stage %#x): (record gone)\n", stage, m, (unsigned)d[i].stage);
            else if (!strcmp(r->what, "pass"))
                LOG("[vk]   %s mark %u (stage %#x): pass %u color %ux%u fmt %#x, depth %ux%u, fs %016llx\n", stage, m,
                    (unsigned)d[i].stage, r->a, r->b, r->c, r->d, r->e >> 16, r->e & 0xffff, (unsigned long long)r->code);
            else if (!strcmp(r->what, "dispatch"))
                LOG("[vk]   %s mark %u (stage %#x): dispatch %ux%ux%u cs %016llx\n", stage, m, (unsigned)d[i].stage, r->a,
                    r->b, r->c, (unsigned long long)r->code);
            else LOG("[vk]   %s mark %u (stage %#x): post %s %ux%u\n", stage, m, (unsigned)d[i].stage, r->what, r->a, r->b);
        }
    }
}

// The profiler's row boundary: a timestamp, named by what starts the row (the label is already formatted).
static void gpp_mark(VkCommandBuffer cb, const char *label) {
    GpSub *g = &gp_sub[cur_sub];
    if (!g->started || g->gen != prof_generation() || !prof_enabled() || g->n >= GPQ - 1) return;
    g->site[g->n] = prof_site_dyn(label);
    g->draws[g->n] = 0;
    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gpp_qp, (uint32_t)(cur_sub * GPQ) + g->n);
    g->n++;
}

// A mark for both: the one frame of SAVAGEWIND_GPUPROF_AT / `gpuprof` (the "[gpuprof]" log lines), and the profiler's capture.
void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    bool legacy = g_gpuprof_frame && gp_n < GP_MAX - 1;
    if (!legacy && !prof_enabled()) return;
    if (rec_on_recorder()) return;  // (FSR 3's passes when the recorder dispatches it, fsr3_run: a mark is queued commands)
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (legacy) {
        if (!gp_qp) {
            VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = GP_MAX};
            if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; legacy = false; }
        }
        if (legacy) {
            if (!gp_n) {
                rec_CmdResetQueryPool(cb, gp_qp, 0, GP_MAX);
                if (gpd_on < 0) gpd_on = getenv("SAVAGEWIND_GPUPROF_DRAWS") != NULL;
                if (gpd_on && !gpd_qp) {  // (made at the frame's first mark, outside a pass, and reset there)
                    VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = GPD_MAX};
                    if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gpd_qp) != VK_SUCCESS) gpd_on = 0, gpd_qp = VK_NULL_HANDLE;
                }
                if (gpd_on) rec_CmdResetQueryPool(cb, gpd_qp, 0, GPD_MAX);
                gpd_n = 0;
            }
            gpd_stamp(cb, 0, 0);
            rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
            snprintf(gp_label[gp_n], sizeof gp_label[0], "%s", buf);
            gp_draws[gp_n] = 0;
            gp_n++;
        }
    }
    gpp_mark(cb, buf);
}

// A submission's first command buffer begins (outside any render pass): its queries are reset and the first row starts.
static void gp_begin(VkCommandBuffer cb) {
    GpSub *g = &gp_sub[cur_sub];
    g->n = 0;
    g->started = false;
    if (!prof_enabled() || !gp_ready()) return;
    g->gen = prof_generation();
    g->frame = renderer_present_count();
    g->started = true;
    rec_CmdResetQueryPool(cb, gpp_qp, (uint32_t)(cur_sub * GPQ), GPQ);
    gpp_mark(cb, "submission start");
}

// The submission is complete: the closing timestamp, and its results are read once it has finished.
static void gp_end(VkCommandBuffer cb, uint64_t seq) {
    GpSub *g = &gp_sub[cur_sub];
    if (!g->started) return;
    g->started = false;
    if (!g->n) return;
    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gpp_qp, (uint32_t)(cur_sub * GPQ) + g->n);
    g->seq = seq;
    g->submit_ticks = prof_ticks();
    gp_fifo[gp_tail++ % SUBS] = (uint8_t)cur_sub;
}

// Query the device and an advertised host time domain together. Bracketing a device-only driver call with rdtsc
// cannot bound its alignment error: the driver may sample the GPU at any point inside that call.
static bool gp_clocks(uint64_t *gpu, uint64_t *cpu, uint64_t *deviation) {
    static PFN_vkGetCalibratedTimestampsEXT get;
    static int host_ok = -1;
#ifdef _WIN32
    const VkTimeDomainEXT host = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT;
#else
    const VkTimeDomainEXT host = VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT;
#endif
    if (!g_vk.calibrated) return false;
    if (!get) get = (PFN_vkGetCalibratedTimestampsEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetCalibratedTimestampsEXT");
    if (!get) return false;
    if (host_ok < 0) {
        host_ok = 0;
        PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT domains =
            (PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)vkGetInstanceProcAddr(g_vk.inst, "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT");
        VkTimeDomainEXT supported[8];
        uint32_t n = 8;
        if (domains && domains(g_vk.phys, &n, supported) == VK_SUCCESS)
            for (uint32_t i = 0; i < n; i++) if (supported[i] == host) host_ok = 1;
    }
    if (!host_ok) return false;
    VkCalibratedTimestampInfoEXT info[2] = {
        {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, .timeDomain = VK_TIME_DOMAIN_DEVICE_EXT},
        {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, .timeDomain = host}};
    uint64_t stamp[2];
    if (get(g_vk.dev, 2, info, stamp, deviation) != VK_SUCCESS) return false;
    uint64_t host_ns = stamp[1];
#ifdef _WIN32
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    host_ns = (uint64_t)((unsigned __int128)host_ns * 1000000000ull / (uint64_t)frequency.QuadPart);
#endif
    uint64_t c0 = prof_ticks(), now = plat_now_ns(), c1 = prof_ticks();
    double delta = ((double)host_ns - (double)now) * prof_ticks_per_ns();
    *cpu = (uint64_t)((double)(c0 + (c1 - c0) / 2) + delta);
    *deviation += (uint64_t)((double)(c1 - c0) / prof_ticks_per_ns());
    *gpu = stamp[0];
    return true;
}

// (SAVAGEWIND_GPUPROF_AT) a mark from code outside this file: the FidelityFX backend's job labels (vulkan/fsr3.cpp)
void vk_gpuprof_mark(VkCommandBuffer cb, const char *what) {
    gp_mark(cb, "%s", what);
}
void renderer_flush(void);
static uint64_t gp_mask(void);
void vk_gpuprof_report(void) {
    if (!gp_n) return;
    renderer_flush();
    static uint64_t t[GP_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        LOG("[gpuprof] %d marks, %.2f ms first to last (rows: the work after each mark, until the next)\n", gp_n, total);
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
    }
    int nmarks = gp_n;  // (gp_label stays: the depth-only passes below are named by it)
    gp_n = 0;
    if (gpd_n > 1) {  // (SAVAGEWIND_GPUPROF_DRAWS) per fragment shader, and per vertex + fragment pair
        static uint64_t td[GPD_MAX];
        int n = gpd_n;
        gpd_n = 0;
        if (vkGetQueryPoolResults(g_vk.dev, gpd_qp, 0, (uint32_t)n, sizeof td, td, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) return;
        double per = g_vk.props.limits.timestampPeriod / 1e6;
        enum { K = 4096 };
        static struct { uint64_t fs, vs; double ms; uint32_t draws; } agg[2][K];
        int na[2] = {0, 0};
        double draws_ms = 0;
        for (int i = 1; i < n; i++) {
            if (!gpd_rec[i].fs) continue;
            double ms = (double)((td[i] - td[i - 1]) & gp_mask()) * per;
            draws_ms += ms;
            for (int a = 0; a < 2; a++) {
                uint64_t vs = a ? gpd_rec[i].vs : 0;
                int j = 0;
                while (j < na[a] && !(agg[a][j].fs == gpd_rec[i].fs && agg[a][j].vs == vs)) j++;
                if (j == na[a]) { if (na[a] == K) continue; agg[a][j].fs = gpd_rec[i].fs, agg[a][j].vs = vs, agg[a][j].ms = 0, agg[a][j].draws = 0; na[a]++; }
                agg[a][j].ms += ms, agg[a][j].draws++;
            }
        }
        for (int a = 0; a < 2; a++) {
            for (int x = 1; x < na[a]; x++)  // (by time, most first)
                for (int y = x; y > 0 && agg[a][y].ms > agg[a][y - 1].ms; y--) { __typeof__(agg[a][0]) t = agg[a][y]; agg[a][y] = agg[a][y - 1]; agg[a][y - 1] = t; }
            LOG("[gpudraw] %s: %d draws, %.2f ms in draws; the first 40:\n", a ? "per vertex + fragment shader" : "per fragment shader",
                n, draws_ms);
            for (int j = 0; j < na[a] && j < 40; j++)
                LOG("[gpudraw] %6.3f ms %5.1f%% %5u draws  fs %016llx%s%llx\n", agg[a][j].ms, 100 * agg[a][j].ms / (draws_ms > 0 ? draws_ms : 1),
                    agg[a][j].draws, (unsigned long long)agg[a][j].fs, a ? "  vs " : "", a ? (unsigned long long)agg[a][j].vs : 0ull);
        }
        // Depth-only passes (the shadow cascades): each one's draws per fragment shader. Every mark stamped this pool too
        // (gp_mark), so the k-th mark here is gp_label[k].
        enum { DP = 32, DF = 24 };
        static struct { int mark; double ms; uint32_t draws; int nf; struct { uint64_t fs; double ms; uint32_t draws; } f[DF]; } dp[DP];
        int ndp = 0, m = -1, cur = -1;
        for (int i = 0; i < n; i++) {
            if (!gpd_rec[i].fs) {
                m++;
                cur = -1;
                if (m < nmarks && !strncmp(gp_label[m], "pass: 0 color", 13) && ndp < DP) {
                    cur = ndp++;
                    dp[cur].mark = m, dp[cur].ms = 0, dp[cur].draws = 0, dp[cur].nf = 0;
                }
                continue;
            }
            if (cur < 0 || i == 0) continue;
            double ms = (double)((td[i] - td[i - 1]) & gp_mask()) * per;
            dp[cur].ms += ms, dp[cur].draws++;
            int j = 0;
            while (j < dp[cur].nf && dp[cur].f[j].fs != gpd_rec[i].fs) j++;
            if (j == dp[cur].nf) { if (j == DF) continue; dp[cur].f[j].fs = gpd_rec[i].fs, dp[cur].f[j].ms = 0, dp[cur].f[j].draws = 0; dp[cur].nf++; }
            dp[cur].f[j].ms += ms, dp[cur].f[j].draws++;
        }
        for (int k = 0; k < ndp; k++) {
            if (dp[k].ms < 0.05) continue;
            for (int x = 1; x < dp[k].nf; x++)
                for (int y = x; y > 0 && dp[k].f[y].ms > dp[k].f[y - 1].ms; y--) { __typeof__(dp[k].f[0]) t = dp[k].f[y]; dp[k].f[y] = dp[k].f[y - 1]; dp[k].f[y - 1] = t; }
            LOG("[gpudraw] depth-only pass, mark %d (%s): %u draws, %.3f ms in draws, %d fragment shaders\n", dp[k].mark,
                gp_label[dp[k].mark], dp[k].draws, dp[k].ms, dp[k].nf);
            for (int j = 0; j < dp[k].nf && j < 8; j++)
                LOG("[gpudraw]   %6.3f ms %5u draws  fs %016llx\n", dp[k].f[j].ms, dp[k].f[j].draws, (unsigned long long)dp[k].f[j].fs);
        }
    }
}

// Differences of GPU timestamps wrap at the queue's valid bits (36 on some Intel chips).
static uint64_t gp_mask(void) {
    static uint64_t mask;
    if (!mask) {
        uint32_t n = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &n, NULL);
        VkQueueFamilyProperties *q = calloc(n ? n : 1, sizeof *q);
        vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &n, q);
        uint32_t bits = g_vk.qfam < n ? q[g_vk.qfam].timestampValidBits : 64;
        free(q);
        mask = bits >= 64 || bits == 0 ? ~0ull : (1ull << bits) - 1;
    }
    return mask;
}

static void gp_read(GpSub *g, unsigned si) {
    if (!prof_gpu_enabled(g->gen) || !g->n) return;
    static uint64_t t[GPQ + 1];
    if (vkGetQueryPoolResults(g_vk.dev, gpp_qp, (uint32_t)(si * GPQ), g->n + 1, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
    double tpn = prof_ticks_per_ns() * g_vk.props.limits.timestampPeriod;  // CPU ticks per GPU tick
    uint64_t gpu_now, cpu_now, deviation = 0;
    uint64_t base;  // CPU tick of t[0]
    bool calibrated = gp_clocks(&gpu_now, &cpu_now, &deviation);
    if (calibrated) base = cpu_now - (uint64_t)((double)((gpu_now - t[0]) & gp_mask()) * tpn);
    else base = g->submit_ticks;  // (no calibration: the submission started when it was handed over, the GPU not backed up)
    static uint32_t calibration_site, deviation_site;
    if (!calibration_site) calibration_site = prof_site_dyn("GPU clock calibrated");
    if (!deviation_site) deviation_site = prof_site_dyn("GPU clock deviation ns");
    prof_put_gen(g->gen, PROF_GPU_COUNTER, calibration_site, base, calibrated, 0);
    if (calibrated) prof_put_gen(g->gen, PROF_GPU_COUNTER, deviation_site, base, deviation, 0);
    if (gp_prev_gen != g->gen) { gp_prev_gen = g->gen; gp_prev_end = 0; }
    static uint32_t idle_site;
    if (!idle_site) idle_site = prof_site_dyn("(gpu idle)");
    if (gp_prev_end && base > gp_prev_end) prof_put_gpu(g->gen, idle_site, gp_prev_end, base, g->frame << 32);
    for (uint32_t i = 0; i < g->n; i++) {
        uint64_t a = base + (uint64_t)((double)((t[i] - t[0]) & gp_mask()) * tpn), b = base + (uint64_t)((double)((t[i + 1] - t[0]) & gp_mask()) * tpn);
        prof_put_gpu(g->gen, g->site[i], a, b, g->draws[i] | (g->frame << 32));
    }
    gp_prev_end = base + (uint64_t)((double)((t[g->n] - t[0]) & gp_mask()) * tpn);
}

// Read the submissions that have finished, oldest first (all of them, waiting if need be, with `block`).
static void gp_collect(bool block) {
    while (gp_head != gp_tail) {
        unsigned si = gp_fifo[gp_head % SUBS];
        GpSub *g = &gp_sub[si];
        if (vk_completed_seq() < g->seq) {
            if (!block) return;
            vk_wait_seq(g->seq);
        }
        gp_read(g, si);
        gp_head++;
    }
}
void vk_gpu_collect(void) {
    if (gp_head != gp_tail) gp_collect(false);
}

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
// The display image (one the game presents) a pass last drew into. The game presents the image it finished a frame
// earlier, so on a frozen frame (objects.c replay) the presented image never changes: `shot` saves this one there.
static NvnTexture *last_display_drawn;
TexBackend *vk_last_display_drawn(void) { return last_display_drawn ? (TexBackend *)last_display_drawn->backend : NULL; }
void vk_display_forget(const NvnTexture *t) { if (last_display_drawn == t) last_display_drawn = NULL; }
static void depth_twin_flush(void);
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    bool benign = cca.benign_end;  // (a submission reads and writes nothing: a cascade_clear_all chain goes on)
    cca.benign_end = true;
    vk_end_pass();
    cca.benign_end = benign;
    depth_twin_flush();  // (the shadow copy's twin, if its passes were the last thing drawn)
    vk_gmem_mirror_copy();
    Sub *s = sub();
    if (!s->main_begun && !s->upload_begun && !wait && !signal) return;
    VkCommandBufferSubmitInfo cbs[2];
    int n = 0;
    tex_async_drain();
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        rec_EndCommandBuffer(s->upload);
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    if (s->ts) rec_CmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 2 + 1);
    gp_end(s->main, submit_seq + 1);
    rec_EndCommandBuffer(s->main);
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                     .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSemaphoreSubmitInfo wt[2];
    uint32_t nwt = 0;
    if (wait)
        wt[nwt++] = (VkSemaphoreSubmitInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                             .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT};
    vk_gmem_sparse_submit();
    if (gmem_sparse_bind_seq)
        wt[nwt++] = (VkSemaphoreSubmitInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                             .semaphore = gmem_sparse_timeline,
                                             .value = gmem_sparse_bind_seq,
                                             .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)n, .pCommandBufferInfos = cbs,
                        .signalSemaphoreInfoCount = signal ? 2 : 1, .pSignalSemaphoreInfos = sig,
                        .waitSemaphoreInfoCount = nwt, .pWaitSemaphoreInfos = wt};
    {
        PROF_T0();
        SW_ACC("submit");
        dl_note("submit %llu", (unsigned long long)submit_seq + 1);
        ubo_check_submit(submit_seq + 1);
        race_probe_submit(submit_seq + 1);
        rec_QueueSubmit2(&si, submit_seq + 1);  // (the recorder: in order with the commands)
        PROF_ADD(prof_submit);
    }
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    pthread_mutex_unlock(&seq_lock);
    cur_sub = (cur_sub + 1) % SUBS;
    stat_flushes++;
    cum_submits++;
    barr.chunk_draws = 0;
    barr.chunk_hold = false;
    ring_retire();
    vk_collect_dead();
}

void renderer_submit(void) {
    gpu_lock();
    vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    gpu_unlock();
}

// Stop admitting new CPU markers first, then close the in-progress submission and retain its delayed results.
// This runs on the profiler's writer, with the same renderer lock as normal submission and query collection.
static void gp_finish_capture(void) {
    gpu_lock();
    renderer_submit();
    gp_collect(true);
    gpu_unlock();
}

void renderer_flush(void) {
    gpu_lock();
    renderer_submit();
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    gpu_unlock();
    vk_wait_seq(s);
    pthread_mutex_lock(&seq_lock);
    if (deferred_seq <= s) deferred_seq = 0;  // (GPU_OVERLAP: everything submitted so far is done)
    pthread_mutex_unlock(&seq_lock);
}

void renderer_sync(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    vk_wait_seq(s);
    pthread_mutex_lock(&seq_lock);
    if (deferred_seq <= s) deferred_seq = 0;
    pthread_mutex_unlock(&seq_lock);
}

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t q = submit_seq + (subs[cur_sub].main_begun || subs[cur_sub].upload_begun ? 1 : 0);
    pthread_mutex_unlock(&seq_lock);
    return q;
}

// CPU / GPU overlap (as LAS Recomp 3fc84bd on Metal, 13398126d66a on Vulkan). BOTW's main thread records frame N+1
// while frame N is translated, then waits in nvnSyncWait for frame N's GPU work, and only then lets the render thread
// submit N+1: the GPU sat idle from the end of each frame until the first piece of the next one was translated (~5 ms
// of ~22 in the open world on a Radeon 660M, which also let the driver lower its clock). The wait is taken one fence
// late: waiting for fence N waits for the fence deferred last time and returns, so at most two frames of GPU work are
// queued and a fence already reached is never deferred. What the game writes meanwhile is its next frame's data, which
// a game built to overlap on the console double-buffers; constant buffers are copied at translation. The render
// targets the CPU reads back (readback_schedule) arrive a frame later, except a one-off one (a photo): a wait on its
// submission is never deferred. SAVAGEWIND_GPU_OVERLAP=0: off (the wait on the frame's own fence, as before).
// (device.c, before any translation) the translator's switches that depend on the device: global memory in two bindings
// where one binding of the whole heap is past maxStorageBufferRange (Mali-G610: 2 GB, the heap 3.25 GB), and read-only
// global memory through copied ranges where gsnap is on (with the GPU overlap, #263). The split is for Mali, AMD's
// Windows driver and any limit under the heap (SAVAGEWIND_VK_GMEM_SPLIT=0/1 turns it off or on). On Turnip (Adreno) even two bindings are past the limit (128 MB):
// a binding past maxStorageBufferRange reads zeros there (BOTW's text came out blank), so the heap is read through its
// buffer device address, which has no such limit. Turnip only by default, as the split is for Mali and AMD
// (SAVAGEWIND_VK_GMEM_BDA=0/1 turns it off or on). AMD's driver (26.10, RX 9070 XT) lost the device seconds into every
// boot with one 3 GB binding and gsnap's shaders, a "read invalid" GPU page fault (#331): it ran with both bindings
// under 2 GB, with gsnap off, or with gsnap copying in every pass, so the in-place read of GLD, not the copies.
// NVIDIA's Windows drivers up to the 592 branch - the last one of the GTX 900 and 10 series is 582 - allocate at most
// 4094 MB at once (maxMemoryAllocationSize). They take a bigger import without an error, but cut its size to 32 bits:
// of a 6 GB heap (More memory for HD textures) 2 GB were mapped, and the GPU faulted as the title screen first drew
// from the rest (#1748: a GTX 1080 and a GTX 1080 Ti on 582.78; the 595 branch and later have no limit, and the same
// heap works there). With one, the heap is two imports, each no bigger than the game's own heap, and two bindings split
// where they meet. SAVAGEWIND_VK_GMEM_SPLIT=2: so on any device with such a heap (tests).
// Intel's Windows driver refuses such an import outright (an Arc B580 on 101.9261, 6166 MB: VK_ERROR_OUT_OF_DEVICE_MEMORY).
// The heap went by address there, so with none to give the shaders didn't read the copies either: no text anywhere
// (#1871). Two imports as well, where its bindings reach that far (Arc: 4095 MB; the Iris Xe's 1023 MB don't); if they
// are refused too, a binding still reads the texts' copies.
void vk_translator_setup(void) {
    VkPhysicalDeviceMaintenance3Properties m3 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES};
    VkPhysicalDeviceDriverProperties drv = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, .pNext = &m3};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drv};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
    const char *split = getenv("SAVAGEWIND_VK_GMEM_SPLIT"), *bda = getenv("SAVAGEWIND_VK_GMEM_BDA");
    uint32_t lim = g_vk.props.limits.maxStorageBufferRange;
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &f);
    bool can_bda = f12.bufferDeviceAddress && f.features.shaderInt64;
    // A heap bigger than the game's own (game_memory_mb) past the limit: two bindings, or its address where even the
    // second binding would be past it (a 6 GB heap on NVIDIA's 4 GB limit)
    // Any heap past the limit, the console's size too: Intel's Windows driver (UHD / Iris Xe, 1023 MB) read zeros past
    // the first gigabyte of one binding, and the game's vertex data there came out broken - the beach sand, the
    // pinwheels spinning wild, holes where water meets a waterfall (#1307)
    bool over = HEAP_MAX > lim;
#ifdef _WIN32
    uint64_t alloc_max = m3.maxMemoryAllocationSize;
    bool intel = drv.driverID == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS && lim >= GMEM_SPLIT_IMPORT;
    if (intel && alloc_max > 4ull << 30) alloc_max = 4ull << 30;  // (whatever it says: only the refusal is known)
    gmem_two_imports = (drv.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY || intel) && HEAP_MAX > alloc_max;
    if (gmem_two_imports) LOG("[vk] the game's memory (%llu MB) is past what this driver allocates at once (%llu MB): two imports\n",
                              (unsigned long long)(HEAP_MAX >> 20), (unsigned long long)(alloc_max >> 20));
#endif
    if (split && atoi(split) == 2) gmem_two_imports = HEAP_MAX > GMEM_SPLIT_IMPORT;
    maxwell_gmem_split_at = gmem_two_imports ? GMEM_SPLIT_IMPORT : GMEM_SPLIT;
    bool past = lim < maxwell_gmem_split_at || HEAP_MAX - maxwell_gmem_split_at > lim;
    // (two imports have no one address. No heap for the shaders, SAVAGEWIND_VK_NO_GMEM, has none either: by address they
    // read nothing then, the HUD's copies included, and every text was invisible, #1748; a binding reads the copies)
    bool no_gmem = getenv("SAVAGEWIND_VK_NO_GMEM") != NULL;
    if (gmem_two_imports || no_gmem) can_bda = false;
    maxwell_gmem_bda = can_bda && (bda ? atoi(bda) != 0 : (drv.driverID == VK_DRIVER_ID_MESA_TURNIP || over) && past);
    maxwell_gmem_bda64 = bda && atoi(bda) == 2;  // (=2: the addresses worked out in 64 bits, as before #1579)
    if (bda && atoi(bda) && !can_bda) LOG("[vk] SAVAGEWIND_VK_GMEM_BDA=1: no one address to read the game's memory by here, or the driver lacks bufferDeviceAddress or shaderInt64\n");
    if (over && past && !maxwell_gmem_bda) LOG("[vk] the game's memory (%llu MB) is past what the shaders can read here\n",
                                              (unsigned long long)(HEAP_MAX >> 20));
    maxwell_gmem_split = maxwell_gmem_bda ? false : split ? atoi(split) != 0 : (g_vk.is_mali && HEAP_MAX > g_vk.props.limits.maxStorageBufferRange) ||
                                                    drv.driverID == VK_DRIVER_ID_AMD_PROPRIETARY || over || gmem_two_imports;
    maxwell_gmem_snap = gsnap_mode() != 0;
    maxwell_gmem_snap_w = maxwell_gmem_snap && !maxwell_gmem_bda && OPT_VAL(GSNAP_CS_W);
    if (maxwell_gmem_snap_w) LOG("[vk] compute storage buffers through VRAM copies: slots %#x\n", (unsigned)OPT_VAL(GSNAP_CS_W));
    // (the heap window too, from here on: translate_program and the precompile set it before translating, but the
    // pre-warm's loads of cached translations read the variant before any translation - with 0+0 there, the global
    // memory shaders' translations were taken for another variant and their pipelines skipped)
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    maxwell_wet_fix = g_settings.wet_fix;  // (Video > Wet grass fix: from the next start, as the translations are made)
    maxwell_lc_extra = getenv("SAVAGEWIND_LC_FS");  // (testing, Light colours: more shaders that glow, "<fs hash>:<3 lamp|4 fire>,...")
    // saturate / fmin / fmax without their NaN tests where the driver's clamp / min / max are known to return the
    // same (translate.c plain_helper): RADV. SAVAGEWIND_XLATE_PLAIN_MINMAX=0 / 1: off / on with any driver.
    maxwell_lean = OPT_VAL(XLATE_LEAN) & MAXWELL_LEAN_ALL;  // (benchopt.h; SAVAGEWIND_OPT_OFF=xlate_lean: what precompilation makes too)
    const char *plain = getenv("SAVAGEWIND_XLATE_PLAIN_MINMAX");
    maxwell_plain_minmax = plain ? atoi(plain) != 0 : drv.driverID == VK_DRIVER_ID_MESA_RADV;
    if (maxwell_plain_minmax) LOG("[vk] translated shaders: saturate / fmin / fmax and float -> integer as the driver's own\n");
    maxwell_cbuf_flat = g_vk.scalar_block;  // (constant buffers read at a computed offset as words: translate.c flat_cbufs)
    // AMD's driver: the light shafts' depth-compare samples in loops with their derivatives given (translate.c
    // maxwell_dref_grad, #1766). SAVAGEWIND_XLATE_DREF_GRAD=0 / 1: off / on with any driver.
    const char *dgrad = getenv("SAVAGEWIND_XLATE_DREF_GRAD");
    maxwell_dref_grad = dgrad && *dgrad ? atoi(dgrad) != 0 : drv.driverID == VK_DRIVER_ID_AMD_PROPRIETARY;
    if (maxwell_dref_grad) LOG("[vk] translated shaders: depth-compare samples in loops with their derivatives given (#1766)\n");
    if (maxwell_wet_fix) LOG("[vk] wet grass fix on\n");
    {   // (Video > Stars: from the next start, as the translations are made; settings.h STARS_*)
        static const float gain[STARS_COUNT] = {1.0f, 4.0f, 6.0f, 8.0f}, size[STARS_COUNT] = {1.0f, 2.0f, 2.5f, 3.0f};
        int lv = g_settings.stars >= 0 && g_settings.stars < STARS_COUNT ? g_settings.stars : 0;
        maxwell_star_gain = gain[lv], maxwell_star_size = size[lv];
        const char *eg = getenv("SAVAGEWIND_STAR_GAIN"), *es = getenv("SAVAGEWIND_STAR_SIZE");  // (testing: other values)
        if (eg && atof(eg) > 0) maxwell_star_gain = (float)atof(eg);
        if (es && atof(es) > 0) maxwell_star_size = (float)atof(es);
        if (maxwell_star_gain != 1.0f || maxwell_star_size != 1.0f)
            LOG("[vk] stars: %gx brightness, %gx size\n", maxwell_star_gain, maxwell_star_size);
    }
    LOG("[vk] shader global memory: %s (storage buffer limit %u MB), the HUD's reads %s\n",
        maxwell_gmem_bda ? "by address" : maxwell_gmem_split ? "two bindings" : "one binding", lim >> 20,
        maxwell_gmem_snap ? "through copies" : "in place");
}

bool gpu_overlap(void) {
    static int on = -1;
    if (on < 0) {
        on = !getenv("SAVAGEWIND_GPU_OVERLAP") || atoi(getenv("SAVAGEWIND_GPU_OVERLAP"));
        LOG("[vk] GPU overlap %s (the game's frame fence waited one frame late; SAVAGEWIND_GPU_OVERLAP=0: off)\n", on ? "on" : "off");
    }
    return on;
}

// (GPU overlap) Occlusion query results read on time. The game reads its SAMPLES_PASSED reports after waiting on its
// frame fence, which the overlap lets return a frame early: it read reports the GPU hadn't counted yet, and in
// Kakariko the morning fog, faded in, went out at once for good (Mali-G610: the GPU there is still on the frame
// before). Not deferring the waits on submissions with a report in them fixed it at 27 FPS instead of 30; waiting only
// up to that submission, the rest of the frame still overlapped, fixed it at 30 (a copy back of a photo, the other
// one-off wait, is in its submission too). Neither helped written early with the count before, nor any wait on other
// GPU results. (Waiting only up to the one-off submission is what renderer_wait_seq does for every one-off wait, on
// every GPU: the PR's SAVAGEWIND_VK_OVERLAP_SYNC_PARTIAL switch is not needed.) On by default on Mali:
// SAVAGEWIND_VK_OVERLAP_SYNC_QUERIES=0/1 turns it off or on.
static bool mali_default(const char *env) {
    const char *e = getenv(env);
    return e ? atoi(e) != 0 : g_vk.is_mali;
}
static bool oneshot_queries(void) {
    static int on = -1;
    if (on < 0) { on = mali_default("SAVAGEWIND_VK_OVERLAP_SYNC_QUERIES"); if (on) LOG("[vk] GPU overlap: query reports waited for\n"); }
    return on;
}

// (GPU overlap) A fence the game is told is done before the GPU is: its submission is at least in the driver's hands.
// The overlap counts on the GPU working on that frame while the game writes its next frame's data, double-buffered, into
// the memory the frame before it used. Since Alpha 5 plain presents are made by the recorder thread (device.c
// present_on_recorder): an external frame limiter (RivaTuner, Radeon Chill) that sleeps inside vkQueuePresentKHR held
// the recorder there, and the frame the game was told was done had not even been submitted when the game wrote into
// what it reads. Rain and torch particles (vertex data both the CPU and storing shaders write, read in place, which
// vdyn can't copy) came out stretched across the screen for a frame (#620, #629, #683, #717, #776; reproduced with
// SAVAGEWIND_DEBUG_PRESENT_LIMIT=60 on an RTX 3060, and gone with the recorder off or presents on a thread of their own).
// Measured with SAVAGEWIND_VK_RACE_PROBE=1 in Lanayru's heavy rain: ~20% of that vertex data was written by the CPU
// between its translation and its submission with the limiter, ~0% without. Waiting here for the submission costs
// nothing without such a limiter (the recorder is done with it by then), and with one, the game waits in its own frame
// fence, as it did with presents on the translating thread. SAVAGEWIND_VK_OVERLAP_HANDOVER=0: not waited for.
static void deferred_handed_over(uint64_t seq) {
    static int on = -1;
    if (on < 0) on = !getenv("SAVAGEWIND_VK_OVERLAP_HANDOVER") || atoi(getenv("SAVAGEWIND_VK_OVERLAP_HANDOVER"));
    if (on && rec_on() && seq > rec_submitted()) rec_wait_submitted(seq);
}

void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    if (seq > s) seq = s;  // not submitted yet (other thread): everything submitted so far
    if (gpu_overlap() && oneshot_seq && oneshot_seq <= seq && oneshot_seq > vk_completed_seq()) {
        // A one-off readback in what this waits for: its own submission now (the CPU reads this frame's pixels), and
        // the deferred fence; this one stays deferred, so the rest of the frame stays queued. Waiting for everything
        // up to this fence drained the GPU: ~5 ms hitches, 1 frame in 20 at Hyrule Castle, where BOTW reads ~20 small
        // targets back every 20-200 frames, each a "one-off" here. SAVAGEWIND_ONESHOT_FULL=1: that full wait.
        static int full = -1;
        if (full < 0) full = getenv("SAVAGEWIND_ONESHOT_FULL") != NULL;
        uint64_t prev = deferred_seq, need = full ? seq : oneshot_seq > prev ? oneshot_seq : prev;
        deferred_seq = need >= seq ? 0 : seq;
        pthread_mutex_unlock(&seq_lock);
        if (need < seq) deferred_handed_over(seq);
        static int nlog;
        if (nlog < 20) {
            nlog++;
            LOG("[vk] GPU overlap: a one-off readback in submission %llu, waited for %llu of %llu\n",
                (unsigned long long)oneshot_seq, (unsigned long long)need, (unsigned long long)seq);
        }
        vk_wait_seq(need);
        vdyn_check(need);
        race_probe_check(need);
        return;
    }
    if (gpu_overlap()) {
        if (vk_completed_seq() >= seq) {
            if (seq >= deferred_seq) deferred_seq = 0;  // (in order: the older one is done too)
            pthread_mutex_unlock(&seq_lock);
            vdyn_check(seq);  // (with a frame rate cap the GPU is done by now in most frames: no real wait below)
            race_probe_check(seq);
            readbacks_apply();
            return;
        }
        uint64_t prev = deferred_seq;
        if (seq > prev) {  // a newer fence: the deferred one is waited for now, this one at the next call
            deferred_seq = seq;
            pthread_mutex_unlock(&seq_lock);
            deferred_handed_over(seq);
            if (!prev) return;
            seq = prev;
        } else {  // the deferred fence again, or an older one: a real wait on it
            if (seq == prev) deferred_seq = 0;
            pthread_mutex_unlock(&seq_lock);
        }
        vk_wait_seq(seq);
        vdyn_check(seq);
        race_probe_check(seq);
        return;
    }
    pthread_mutex_unlock(&seq_lock);
    vk_wait_seq(seq);
    vdyn_check(seq);
    race_probe_check(seq);
}

// A call per set costs the driver a lock, a free-list walk and a handle write (~0.25 ms a frame at ~3000 new sets). Sets
// are taken from the pool in growing batches of one layout (a few draws' worth: 1, 2, 4, 8, 16) and handed out one by
// one; a batch belongs to one submission's pool, so it dies with that pool's reset (the slot's seq changes then).
#define ASET_CACHE 16
#define ASET_BATCH 16
static VkDescriptorSet vk_alloc_set_one(VkDescriptorSetLayout layout, int count, VkDescriptorSet *out);
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    static struct { VkDescriptorSetLayout layout; Sub *s; uint64_t seq; int pool, n, next; VkDescriptorSet set[ASET_BATCH]; } cache[ASET_CACHE];
    Sub *s = sub();
    uint32_t h = (uint32_t)(((uintptr_t)layout >> 4) * 2654435761u) >> 28;  // (16 entries)
    __typeof__(cache[0]) *c = &cache[h];
    if (c->layout == layout && c->s == s && c->seq == s->seq && c->pool == s->cur_pool && c->n > 0) return c->set[--c->n];
    if (c->layout != layout) { c->layout = layout; c->next = 1; }
    else if (c->next < ASET_BATCH) c->next *= 2;
    VkDescriptorSet got[ASET_BATCH];
    int want = c->next;
    VkDescriptorSet first = vk_alloc_set_one(layout, want, got);
    // (vk_alloc_set_one returned with the pool that served it in s->cur_pool; want sets are in got[], or one in `first`)
    if (want > 1 && first == VK_NULL_HANDLE) {
        for (int i = 1; i < want; i++) c->set[i - 1] = got[i];
        c->n = want - 1;
        c->s = s; c->seq = s->seq; c->pool = s->cur_pool;
        return got[0];
    }
    c->n = 0;
    return first;
}

// count sets of one layout. count > 1: filled into out[] and VK_NULL_HANDLE returned when a pool took them all in one
// call; otherwise (single set, or the batch didn't fit) one set returned.
static VkDescriptorSet vk_alloc_set_one(VkDescriptorSetLayout layout, int count, VkDescriptorSet *out) {
    Sub *s = sub();
    for (;;) {
        if (s->cur_pool == s->npools) {
            if (s->npools == 64) FATAL("descriptor pools exhausted\n");
            VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32768}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16384},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768},
                                            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4096}, {VK_DESCRIPTOR_TYPE_SAMPLER, 4096},
                                            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 32768},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024}};  // (TAA's compute passes)
            VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192,
                                             .poolSizeCount = 7, .pPoolSizes = sizes};
            VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &s->pools[s->npools++]));
        }
        if (count > 1) {
            VkDescriptorSetLayout ls[ASET_BATCH];
            for (int i = 0; i < count; i++) ls[i] = layout;
            VkDescriptorSetAllocateInfo bai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                               .descriptorPool = s->pools[s->cur_pool], .descriptorSetCount = (uint32_t)count, .pSetLayouts = ls};
            if (vkAllocateDescriptorSets(g_vk.dev, &bai, out) == VK_SUCCESS) return VK_NULL_HANDLE;
            count = 1;  // (this pool is nearly full: take sets one at a time, as before, until it is)
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = s->pools[s->cur_pool], .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet set;
        VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &set);
        if (r == VK_SUCCESS) return set;
        s->cur_pool++;
    }
}

// ================================================================== transient memory ring
// 64 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed.
#define CHUNK_SIZE (64ull << 20)
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq; } Chunk;
static Chunk *chunks;
static int nchunks, active = -1;

static int new_chunk(uint64_t size) {
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info));
    c->ptr = info.pMappedData;
    c->size = size;
    return nchunks++;
}

static void ring_retire(void) {}  // chunks are recycled lazily in vk_transient

VkSpan vk_transient(uint64_t size, uint64_t align) {
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size;
            upload_unflushed += size;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
    }
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
    if (pick < 0) pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE);
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    stat_upload_bytes += size;
    upload_unflushed += size;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
// Host-cached memory need not be coherent (Mali-G610: it isn't): the CPU's caches can still hold what an earlier
// readback left there, so vk_readback_sync before reading - each readback reuses the same buffer, and without it a
// copy read back right after another got largely the first one's bytes.
static VmaAllocation readback_mem;
void vk_readback_sync(void) { if (readback_mem) vmaInvalidateAllocation(g_vk.vma, readback_mem, 0, VK_WHOLE_SIZE); }
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static VmaAllocation mem;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info));
        ptr = info.pMappedData;
        readback_mem = mem;
    }
    return (VkSpan){buf, 0, ptr};
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    VkSpan s = vk_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Per-draw constants that usually repeat the previous draw's (scale table, tint, driver constants): reuse that copy
// while it's identical, within one submission. slot: one per kind of data (DEDUPE_*, exec/internal.h).
// alloc: the span's size when more than the bytes compared and copied (the rest is never read)
VkSpan copy_dedupe_in(int slot, const void *data, uint64_t size, uint64_t alloc, uint64_t align) {
    static struct { uint64_t seq, size; uint8_t data[0x800]; VkSpan span; } last[DEDUPE_SLOTS];
    uint64_t seq = vk_pending_seq();
    if (size > sizeof last[0].data) return vk_transient_copy(data, size, align);
    if (last[slot].seq == seq && last[slot].size == size && !memcmp(last[slot].data, data, size)) return last[slot].span;
    VkSpan s = vk_transient(alloc > size ? alloc : size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    last[slot].seq = seq; last[slot].size = size; memcpy(last[slot].data, data, size); last[slot].span = s;
    return s;
}
VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    return copy_dedupe_in(slot, data, size, 0, align);
}

// Guest memory copied once per command list: draws binding the same range share the copy, also across the pieces the
// list goes to the GPU in (a shared copy keeps its chunk for the latest piece using it). Each list starts over (the game
// writes the next frame's data in place), and so does any other write to guest memory while a list runs
// (guest_copy_flush). UpdateUniformBuffer (BOTW 1.8.2: ~450 a frame, into ~40 small ranges) drops only the copies over
// the range it wrote: each copy keeps the update count it was made at and which written ranges it covers. (Copies used
// to be shared within one GPU piece of ~300 draws and every UpdateUniformBuffer dropped them all: ~3000 copies, ~15 MB,
// a frame in the open world.)
// 4-way set-associative cache (2048 sets x 4 ways = 8192 entries) prevents hot UBO/vertex hash collisions.
#define GCOPY_SETS 2048
#define GCOPY_WAYS 4
#define UUB_MAX 64
typedef struct { uint64_t addr, size, gen, serial, mask; int chunk; VkSpan span; } GcopyEntry;
static GcopyEntry gcopy[GCOPY_SETS][GCOPY_WAYS];
static uint8_t gcopy_rr[GCOPY_SETS];
uint64_t gcopy_gen = 1;
uint64_t gcopy_last_mask;  // (opt set_reuse) the UpdateUniformBuffer ranges (uubt bits) the copy guest_copy last returned covers
UubEntry uubt[UUB_MAX];  // ranges UpdateUniformBuffer wrote, with the last update's count
int nuub;
uint64_t uub_serial;
// (mvec_sync: the motion vector thread reads guest memory after the draw that handed it the ranges, mvec.c)
void guest_copy_flush(void) { mvec_sync(); tex_async_drain(); __atomic_fetch_add(&gcopy_gen, 1, __ATOMIC_RELAXED); }

#define UUB_BLOCK_SHIFT 14
#define UUB_BLOCK_BITS 4096
static uint64_t uub_lo = ~0ull, uub_hi;
static uint64_t uub_blocks[UUB_BLOCK_BITS / 64];

static void uub_blocks_add(uint64_t lo, uint64_t hi) {
    if (lo < uub_lo) uub_lo = lo;
    if (hi > uub_hi) uub_hi = hi;
    uint64_t b0 = lo >> UUB_BLOCK_SHIFT, b1 = hi > lo ? (hi - 1) >> UUB_BLOCK_SHIFT : b0;
    if (b1 - b0 >= UUB_BLOCK_BITS) { memset(uub_blocks, 0xff, sizeof uub_blocks); return; }
    for (uint64_t b = b0; b <= b1; b++) uub_blocks[(b & (UUB_BLOCK_BITS - 1)) >> 6] |= 1ull << (b & 63);
}

static void uub_blocks_rebuild(void) {
    uub_lo = ~0ull;
    uub_hi = 0;
    memset(uub_blocks, 0, sizeof uub_blocks);
    for (int i = 0; i < nuub; i++) uub_blocks_add(uubt[i].lo, uubt[i].hi);
}

static inline bool uub_maybe(uint64_t lo, uint64_t hi) {
    if (!nuub || hi <= uub_lo || lo >= uub_hi) return false;
    if (hi <= lo) return true;
    uint64_t b0 = lo >> UUB_BLOCK_SHIFT, b1 = (hi - 1) >> UUB_BLOCK_SHIFT;
    if (b1 - b0 >= 8) return true;
    for (uint64_t b = b0; b <= b1; b++)
        if (uub_blocks[(b & (UUB_BLOCK_BITS - 1)) >> 6] >> (b & 63) & 1) return true;
    return false;
}

// UpdateUniformBuffer wrote [lo, hi)
static void uub_note(uint64_t lo, uint64_t hi) {
    uub_serial++;
    for (int i = 0; i < nuub; i++)
        if (lo < uubt[i].hi && uubt[i].lo < hi) {
            if (lo < uubt[i].lo || hi > uubt[i].hi) {  // (grown: copies made before don't know it covers them)
                if (lo < uubt[i].lo) uubt[i].lo = lo;
                if (hi > uubt[i].hi) uubt[i].hi = hi;
                uub_blocks_add(uubt[i].lo, uubt[i].hi);
                guest_copy_flush();
            }
            uubt[i].serial = uub_serial;
            return;
        }
    if (nuub < UUB_MAX) {
        uubt[nuub++] = (__typeof__(uubt[0])){lo, hi, uub_serial};
        uub_blocks_add(lo, hi);
    } else {  // (full: the range written longest ago gives its place. Kept full, every update to a 65th range dropped
              // every copy for the rest of the session: after long play or teleports, PR #824)
        int lru = 0;
        for (int i = 1; i < UUB_MAX; i++)
            if (uubt[i].serial < uubt[lru].serial) lru = i;
        uubt[lru] = (__typeof__(uubt[0])){lo, hi, uub_serial};
        uub_blocks_rebuild();
    }
    guest_copy_flush();  // (a range copies made before don't know; and a copy's mask names places, whose range changed)
}

static int stage_cpu_opts(void);
// (counters of the render thread, read by the control thread: a plain load and store, not a locked add)
static inline void stat_bump(_Atomic uint64_t *c) {
    atomic_store_explicit(c, atomic_load_explicit(c, memory_order_relaxed) + 1, memory_order_relaxed);
}

// The same table in one cache line an entry (cpuopts bit 64): an entry above is 72 bytes, so most straddle two lines
// and the four ways of a set span five. Here each way is one aligned 64-byte line, a set four lines, with the same
// ways, slot function and replacement as above, so both tables answer every call alike. (On the direct-mapped table
// this was first written for, the first read of the slot was 0.36 ms a frame of the queue thread in a profile capture:
// 482 of guest_copy's 757 samples, 8,900 sets a frame.) A size over 4 GB takes the table above.
typedef struct { uint64_t addr, gen, serial, mask; uint32_t size, chunk; VkSpan span; } GCopyLine;
_Static_assert(sizeof(GCopyLine) == 64, "a guest copy entry is one cache line");
static GCopyLine gcopy_line[GCOPY_SETS][GCOPY_WAYS] __attribute__((aligned(64)));
static uint8_t gcopy_line_rr[GCOPY_SETS];
// opt gcopy_tags: each set's ways also have a 32-byte tag line (the low 32 bits of their gen and a 32-bit key of addr and
// size, independent of the set index), 64 KB in all. A lookup reads that one line, and a way's 64-byte entry only on a
// key match (still compared whole) or to fill it: a miss read all four entry lines of a 512 KB table, the size of the
// core's L2, each set touched ~5 times a frame (the sampler put 0.42 of guest_copy's 0.48 ms a frame at the castle on
// the loads of the ways' gen). The tags are kept with the entries whether the switch is on or off; same ways, same
// replacement, the same answers.
static struct { uint32_t gen[GCOPY_WAYS], key[GCOPY_WAYS]; } gcopy_tag[GCOPY_SETS] __attribute__((aligned(32)));
static inline uint32_t gcopy_key(uint64_t addr, uint64_t size) {
    uint64_t h = (addr * 0xC2B2AE3D27D4EB4Full) ^ (size * 0x165667B19E3779F9ull);
    return (uint32_t)(h >> 32) | 1;
}
static inline uint32_t gcopy_slot(uint64_t addr, uint64_t size) {
    uint64_t h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    return (uint32_t)(h ^ (h >> 32)) & (GCOPY_SETS - 1);
}
static VkSpan guest_copy_line(uint64_t addr, uint64_t size) {
    uint32_t set = gcopy_slot(addr, size);
    GCopyLine *ways = gcopy_line[set];
    uint64_t gen = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    int victim = -1;
    bool tags = OPT_ON(GCOPY_TAGS);
    uint32_t key = gcopy_key(addr, size);
    for (int w = 0; w < GCOPY_WAYS; w++) {
        if (tags) {  // (the tag line: an entry's own line read only on a key match)
            if (gcopy_tag[set].gen[w] != (uint32_t)gen) {
                if (victim < 0) victim = w;
                continue;
            }
            if (gcopy_tag[set].key[w] != key) continue;
        }
        GCopyLine *e = &ways[w];
        if (e->gen != gen) {
            if (victim < 0) victim = w;
            continue;
        }
        if (e->addr == addr && e->size == (uint32_t)size) {
            bool stale = false;
            for (uint64_t m = e->mask; m && !stale; m &= m - 1) stale = uubt[__builtin_ctzll(m)].serial > e->serial;
            if (!stale) {
                uint64_t pending = vk_pending_seq();
                if (chunks[e->chunk].seq < pending) chunks[e->chunk].seq = pending;
                stat_gcopy_hit++;
                gcopy_last_mask = e->mask;  // (opt set_reuse: as the table above)
                return e->span;
            }
            victim = w;  // reuse the stale entry directly
            break;
        }
    }
    if (victim < 0) {
        victim = gcopy_line_rr[set];
        gcopy_line_rr[set] = (uint8_t)((victim + 1) & (GCOPY_WAYS - 1));
    }
    stat_gcopy_miss++;
    stat_gcopy_bytes += size;
    VkSpan s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    uint64_t mask = 0;
    if (uub_maybe(addr, addr + size)) {
        for (int i = 0; i < nuub; i++)
            if (addr < uubt[i].hi && uubt[i].lo < addr + size) mask |= 1ull << i;
    }
    GCopyLine *e = &ways[victim];
    e->addr = addr; e->size = (uint32_t)size; e->gen = gen; e->serial = uub_serial; e->mask = mask; e->chunk = (uint32_t)active; e->span = s;
    gcopy_tag[set].gen[victim] = (uint32_t)gen, gcopy_tag[set].key[victim] = key;
    gcopy_last_mask = mask;  // (opt set_reuse: as the table above)
    return s;
}

VkSpan guest_copy(uint64_t addr, uint64_t size) {
    if (size <= UINT32_MAX && (stage_cpu_opts() & 64)) return guest_copy_line(addr, size);
    uint64_t h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t set = (uint32_t)(h ^ (h >> 32)) & (GCOPY_SETS - 1);
    GcopyEntry *ways = gcopy[set];
    uint64_t gen = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    int victim = -1;
    for (int w = 0; w < GCOPY_WAYS; w++) {
        GcopyEntry *e = &ways[w];
        if (e->gen != gen) {
            if (victim < 0) victim = w;
            continue;
        }
        if (e->addr == addr && e->size == size) {
            bool stale = false;
            for (uint64_t m = e->mask; m && !stale; m &= m - 1) stale = uubt[__builtin_ctzll(m)].serial > e->serial;
            if (!stale) {
                uint64_t pending = vk_pending_seq();
                if (chunks[e->chunk].seq < pending) chunks[e->chunk].seq = pending;
                stat_gcopy_hit++;
                gcopy_last_mask = e->mask;  // (opt set_reuse)
                return e->span;
            }
            victim = w;  // reuse the stale entry directly
            break;
        }
    }
    if (victim < 0) {
        victim = gcopy_rr[set];
        gcopy_rr[set] = (uint8_t)((victim + 1) & (GCOPY_WAYS - 1));
    }
    stat_gcopy_miss++;
    stat_gcopy_bytes += size;
    VkSpan s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    uint64_t mask = 0;
    if (uub_maybe(addr, addr + size)) {
        for (int i = 0; i < nuub; i++)
            if (addr < uubt[i].hi && uubt[i].lo < addr + size) mask |= 1ull << i;
    }
    ways[victim] = (GcopyEntry){addr, size, gen, uub_serial, mask, active, s};
    gcopy_last_mask = mask;
    return s;
}

// ================================================================== worker threads (shader / pipeline builds)
// First-use compiles run off the render thread; draws needing them are skipped until ready (as on Metal).
// SAVAGEWIND_SYNC_SHADERS=1 builds on first use, blocking (deterministic tests).
typedef struct Job { void (*fn)(void *); void *arg; struct Job *next; } Job;
static Job *jobs_head, *jobs_tail;
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;

static void *worker(void *a) {
    (void)a;
    prof_thread_name("shader-worker");
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs_head) pthread_cond_wait(&jobs_cond, &jobs_lock);
        Job *j = jobs_head;
        jobs_head = j->next;
        if (!jobs_head) jobs_tail = NULL;
        pthread_mutex_unlock(&jobs_lock);
        j->fn(j->arg);
        free(j);
    }
    return NULL;
}

static bool job_run_one(void) {
    pthread_mutex_lock(&jobs_lock);
    Job *j = jobs_head;
    if (j) {
        jobs_head = j->next;
        if (!jobs_head) jobs_tail = NULL;
    }
    pthread_mutex_unlock(&jobs_lock);
    if (!j) return false;
    j->fn(j->arg);
    free(j);
    return true;
}

// Shaders and pipelines compile where they are first needed, the draw waiting for them (a short stutter the first time
// an effect appears), unless the "Asynchronous shaders" setting is on: then they compile on other threads and draws
// that need them are skipped meanwhile. That loses what the game draws only once: the save file's screenshot (a
// blit into a 256x144 texture, read back right after) came out as whatever the GPU memory held.
// SAVAGEWIND_SYNC_SHADERS / SAVAGEWIND_ASYNC_SHADERS override the setting.
static bool sync_shaders(void) {
    static int env = -1;
    if (env < 0) env = getenv("SAVAGEWIND_SYNC_SHADERS") ? 1 : getenv("SAVAGEWIND_ASYNC_SHADERS") ? 0 : 2;
    return env == 2 ? !g_settings.async_shaders : env;
}

// Shader translation: one dedicated thread (the translator's debugging switches are globals, set per translation -
// the translation itself is re-entrant - and translating on the game thread cost up to ~90 ms per frame on entering
// an area). Compiles go on to the workers.
static pthread_mutex_t translate_lock = PTHREAD_MUTEX_INITIALIZER;  // (compute shaders translate on the game thread)
static Job *tjobs_head, *tjobs_tail;
static pthread_mutex_t tjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tjobs_cond = PTHREAD_COND_INITIALIZER;
static void *translator(void *a) {
    (void)a;
    prof_thread_name("translator");
    for (;;) {
        pthread_mutex_lock(&tjobs_lock);
        while (!tjobs_head) pthread_cond_wait(&tjobs_cond, &tjobs_lock);
        Job *j = tjobs_head;
        tjobs_head = j->next;
        if (!tjobs_head) tjobs_tail = NULL;
        pthread_mutex_unlock(&tjobs_lock);
        j->fn(j->arg);
        free(j);
    }
    return NULL;
}

// These queues live for the process. Only publish work if a consumer started: a draw can help with a
// compile, but nothing else drains the translation queue. The translator and renderer can both start the pool.
static bool start_shader_threads(void *(*fn)(void *), int n, const char *name) {
    int started = 0, error = 0;
    for (int i = 0; i < n; i++) {
        pthread_t t;
        int rc = pthread_create(&t, NULL, fn, NULL);
        if (rc) error = rc;
        else started++;
    }
    if (started < n) LOG("[vk] %s: started %d of %d threads (pthread_create: %d)\n", name, started, n, error);
    return started != 0;
}

static bool translator_ready, workers_ready;
static void start_translator(void) { translator_ready = start_shader_threads(translator, 1, "shader translator"); }
static void start_workers(void) {
    // first entry into an area builds dozens of pipelines at once: use most of the CPU (draws wait for them). The
    // processors the game runs on (plat_cpu_placement may leave out SMT siblings), not every one of the system's.
    int n = plat_cpu_count() - 4;
    if (n < 4) n = 4;
    if (n > 16) n = 16;
    workers_ready = start_shader_threads(worker, n, "shader workers");
}

static void run_translate(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start_translator);
    if (!translator_ready) { fn(arg); return; }
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&tjobs_lock);
    if (tjobs_tail) tjobs_tail->next = j; else tjobs_head = j;
    tjobs_tail = j;
    pthread_cond_signal(&tjobs_cond);
    pthread_mutex_unlock(&tjobs_lock);
}

static void run_job(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start_workers);
    if (!workers_ready) { fn(arg); return; }
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    if (jobs_tail) jobs_tail->next = j; else jobs_head = j;
    jobs_tail = j;
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}

// ================================================================== state
ExecState st;

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

// (SAVAGEWIND_VK_PROF) called once per presented frame: frames over 50 ms are logged with where their time went.
// present_ns: time in backend_present's acquire/blit/present.
extern uint64_t g_pace_sleep_ns;  // (objects.c present_pace)
void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    perfcount_add(PC_PRESENT_NS, present_ns);
    perfcount_add(PC_UPLOAD_BYTES, upload_unflushed);  // (the frame's ring spans: see upload_unflushed)
    upload_unflushed = 0;
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_xwait, l_draws, l_subs, l_comp, l_valloc, hitch_ns;
    if (!hitch_ns) hitch_ns = getenv("SAVAGEWIND_HITCH_MS") ? (uint64_t)atoi(getenv("SAVAGEWIND_HITCH_MS")) * 1000000ull : 50000000ull;
    uint64_t now = SDL_GetTicksNS();
    uint64_t comp = prof_c_tr + prof_c_prog + prof_c_pipe + prof_c_comp, valloc = atomic_load(&g_vram_alloc_ns);
    if (comp < l_comp) l_comp = 0;  // (the fps line took the counters)
    // (the game's threads in this frame, kernel.c kernel_frame_split: what "other" is made of)
    static KFrameSplit split;
    char sb[512];
    kernel_frame_split(&split, 1, sb, sizeof sb);
    if (last_t && now - last_t > hitch_ns) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cum_wait - l_wait;
        extern uint64_t g_present_split[6];
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f, compiles %.1f) + present %.1f (acquire %.1f "
            "end %.1f draw %.1f submit %.1f present %.1f slot %.1f) + other %.1f (pace %.1f); %llu draws, %llu submits, compiles %d pending; "
            "exec waits %.1f; vkAllocateMemory %.1f; the game's threads: %s\n",
            (unsigned long long)frame, dt / 1e6, ex / 1e6, wt / 1e6, (comp - l_comp) / 1e6, present_ns / 1e6,
            g_present_split[0] / 1e6, g_present_split[1] / 1e6, g_present_split[2] / 1e6, g_present_split[3] / 1e6,
            g_present_split[4] / 1e6, g_present_split[5] / 1e6,
            ((double)dt - ex - present_ns) / 1e6, g_pace_sleep_ns / 1e6, (unsigned long long)(cum_draws - l_draws),
            (unsigned long long)(cum_submits - l_subs),
            atomic_load(&stat_compiles), (cum_xwait - l_xwait) / 1e6, (valloc - l_valloc) / 1e6, sb);
    }
    { extern uint64_t g_present_split[6]; memset(g_present_split, 0, sizeof g_present_split); }
    g_pace_sleep_ns = 0;
    l_comp = comp;
    l_valloc = valloc;
    last_t = now; l_exec = cum_exec; l_wait = cum_wait; l_xwait = cum_xwait; l_draws = cum_draws; l_subs = cum_submits;
}

const char *renderer_stats(void) {
    static int dumps, always = -1;
    if (always < 0) always = getenv("SAVAGEWIND_LOG_CMD_COUNTS") != NULL;  // (debugging) every interval, not just the first 3
    if (dumps++ < 3 || always) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped, %llu passes, %llu dispatches, %llu flushes, wait %.0fms, compile %d (warm %d), fbcopy %llu (+%llu live), upload %.1fMB",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_flushes, (double)stat_wait_ns / 1e6,
             atomic_exchange(&stat_compiles, 0), atomic_exchange(&stat_warm, 0), (unsigned long long)stat_feedback_copies, (unsigned long long)stat_feedback_live,
             (double)stat_upload_bytes / 1048576.0);
    {
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, ", sets %llu (%llu shared), fbloop %llu (%llu barriers), gmem waits %llu holds %llu",
                 (unsigned long long)stat_sets, (unsigned long long)stat_sets_reused, (unsigned long long)stat_feedback_loops,
                 (unsigned long long)stat_feedback_barriers, (unsigned long long)stat_gw_waits, (unsigned long long)stat_gw_holds);
        n = strlen(stats_text);
        int wq = atomic_load(&stat_whole_queued), wb = atomic_load(&stat_whole_built), wf = atomic_load(&stat_whole_failed);
        int wh = atomic_load(&stat_whole_hit);
        if (wq)
            snprintf(stats_text + n, sizeof stats_text - n, ", whole pipes %d cached %d built %d failed %d waiting",
                     wh, wb, wf, wq - wh - wb - wf);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, ", uub %llu (%llu same), gcopy %llu hit %llu miss (%.1f MB)",
                 (unsigned long long)stat_uub, (unsigned long long)stat_uub_same, (unsigned long long)stat_gcopy_hit,
                 (unsigned long long)stat_gcopy_miss, stat_gcopy_bytes / 1048576.0);
        n = strlen(stats_text);
        if (stat_ubo_direct) snprintf(stats_text + n, sizeof stats_text - n, ", cbuf in place %llu", (unsigned long long)stat_ubo_direct);
        n = strlen(stats_text);
        if (stat_chain_barriers) snprintf(stats_text + n, sizeof stats_text - n, ", dispatch chain barriers %llu", (unsigned long long)stat_chain_barriers);
        n = strlen(stats_text);
        if (stat_disp_free) snprintf(stats_text + n, sizeof stats_text - n, ", dispatches free %llu", (unsigned long long)stat_disp_free);
        stat_disp_free = 0;
        n = strlen(stats_text);
        if (stat_build_waits) snprintf(stats_text + n, sizeof stats_text - n, ", build waits %llu", (unsigned long long)stat_build_waits);
        stat_build_waits = 0;
        n = strlen(stats_text);
        if (stat_links_now) snprintf(stats_text + n, sizeof stats_text - n, ", links now %llu", (unsigned long long)stat_links_now);
        stat_links_now = 0;
        n = strlen(stats_text);
        if (stat_clear_folds) snprintf(stats_text + n, sizeof stats_text - n, ", clears folded %llu", (unsigned long long)stat_clear_folds);
        stat_clear_folds = 0;
        n = strlen(stats_text);
        if (stat_cca_all || stat_cca_skip || stat_cca_fallback)  // (opt cascade_clear_all)
            snprintf(stats_text + n, sizeof stats_text - n, ", cascade clears all %llu (layers skipped %llu, fallbacks %llu)",
                     (unsigned long long)stat_cca_all, (unsigned long long)stat_cca_skip, (unsigned long long)stat_cca_fallback);
        n = strlen(stats_text);
        if (stat_cca_broken) snprintf(stats_text + n, sizeof stats_text - n, ", cascade chains broken %llu", (unsigned long long)stat_cca_broken);
        stat_cca_all = stat_cca_skip = stat_cca_fallback = stat_cca_broken = 0;
        n = strlen(stats_text);
        extern uint64_t vk_r8dcc_made;  // (opt r8_dcc: since the start)
        if (vk_r8dcc_made) snprintf(stats_text + n, sizeof stats_text - n, ", r8_dcc images %llu", (unsigned long long)vk_r8dcc_made);
        n = strlen(stats_text);
        if (stat_twin_kept || stat_twin_copied)
            snprintf(stats_text + n, sizeof stats_text - n, ", compute twins kept %llu copied %llu", (unsigned long long)stat_twin_kept,
                     (unsigned long long)stat_twin_copied);
        stat_twin_kept = stat_twin_copied = 0;
        n = strlen(stats_text);
        if (prof_view_unlisted) snprintf(stats_text + n, sizeof stats_text - n, ", unlisted views %llu", (unsigned long long)prof_view_unlisted);
        prof_view_unlisted = 0;
        n = strlen(stats_text);
        if (stat_sr_calls)  // (opt set_reuse)
            snprintf(stats_text + n, sizeof stats_text - n, ", set reuse %llu (sets kept %llu, bindings kept %llu made %llu)",
                     (unsigned long long)stat_sr_calls, (unsigned long long)stat_sr_sets, (unsigned long long)stat_sr_kept,
                     (unsigned long long)stat_sr_made);
        stat_sr_calls = stat_sr_sets = stat_sr_kept = stat_sr_made = 0;
        n = strlen(stats_text);
        tex_track_stats(stats_text + n, sizeof stats_text - n);  // (opt tex_track: textures protected, checks with no hash)
        stat_uub = stat_uub_same = stat_gcopy_hit = stat_gcopy_miss = stat_gcopy_bytes = stat_ubo_direct = stat_chain_barriers = 0;
        ubo_check_done(true);
        stat_gw_waits = stat_gw_holds = 0;
        stat_sets = stat_sets_reused = 0;
        stat_feedback_loops = stat_feedback_barriers = 0;
    }
    stat_feedback_copies = stat_feedback_live = stat_upload_bytes = 0;
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6);
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n,
                 " | draw prep %.0f program %.0f render %.0f ms (feedback %.0f scene %.0f snapshots %.0f gmem-check %.0f pass %.0f); "
                 "indices %.0f ms (%llu direct %llu copied) vertices %.0f ms (%llu direct %llu copied)",
                 prof_pre / 1e6, prof_program / 1e6, prof_render_prep / 1e6, prof_feedback_resolve / 1e6,
                 prof_scene_post / 1e6, prof_snapshots / 1e6, prof_gw_check / 1e6, prof_begin_pass / 1e6,
                 prof_indices / 1e6,
                 (unsigned long long)prof_index_direct, (unsigned long long)prof_index_copy, prof_vertex_bind / 1e6,
                 (unsigned long long)prof_vertex_direct, (unsigned long long)prof_vertex_copy);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | direct heap range checks %llu (%llu cached, %.0f ms)",
                 (unsigned long long)prof_heap_range_checks, (unsigned long long)prof_heap_range_cached,
                 prof_heap_range_check_ns / 1e6);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < 4096; l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        RecStats rs;  // (record.c: the recorder thread's work and every wait on it, this interval)
        rec_stats_take(&rs);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n,
                 " | recorder %s: %llu packets (%.1f MB) busy %.0f ms (%llu wakes) submit %.0f ms, waits: drain %llux %.1f ms,"
                 " seq %llux %.1f ms, full %llux %.1f ms",
                 rec_on() ? "on" : "off", (unsigned long long)rs.packets, rs.bytes / 1048576.0, rs.busy_ns / 1e6,
                 (unsigned long long)rs.wakeups, rs.submit_ns / 1e6, (unsigned long long)rs.drains, rs.drain_ns / 1e6,
                 (unsigned long long)rs.seq_waits, rs.seq_wait_ns / 1e6, (unsigned long long)rs.full_waits, rs.full_ns / 1e6);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu", (unsigned long long)prof_views_created);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | compile ms: translate %.0f (%llu) program %.0f (%llu) pipeline %.0f (%llu) compute %.0f",
                 atomic_exchange(&prof_c_tr, 0) / 1e6, (unsigned long long)atomic_exchange(&prof_c_ntr, 0),
                 atomic_exchange(&prof_c_prog, 0) / 1e6, (unsigned long long)atomic_exchange(&prof_c_nprog, 0),
                 atomic_exchange(&prof_c_pipe, 0) / 1e6, (unsigned long long)atomic_exchange(&prof_c_npipe, 0),
                 atomic_exchange(&prof_c_comp, 0) / 1e6);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
        prof_program = prof_render_prep = prof_indices = prof_vertex_bind = 0;
        prof_index_direct = prof_index_copy = prof_vertex_direct = prof_vertex_copy = 0;
        prof_feedback_resolve = prof_scene_post = prof_snapshots = prof_gw_check = prof_begin_pass = 0;
        prof_heap_range_checks = prof_heap_range_cached = prof_heap_range_check_ns = 0;
    }
    stat_draws = stat_skipped = stat_passes = stat_dispatches = stat_flushes = stat_wait_ns = 0;
    return stats_text;
}

uint64_t vbuf_gen = 1;
uint64_t ubuf_gen[6] = {1, 1, 1, 1, 1, 1};
static uint64_t rt_gen = 1, tex_gen[6] = {1, 1, 1, 1, 1, 1}, prog_key_gen = 1;
// (opt set_reuse) a stage's storage buffers as bound: moved only by a bind that changes one (and st_defaults), with the
// switch on or off (only set_reuse reads it: c0, the driver constants, is made of them)
uint64_t sbuf_gen[6] = {1, 1, 1, 1, 1, 1};

static void st_defaults(void) {
    memset(&st, 0, sizeof st);
    key_gen++;  // (the keys' state changed without a bind: the binds that follow may equal these defaults)
    prog_key_gen++;
    vbuf_gen++;
    for (int i = 0; i < 6; i++) ubuf_gen[i]++, sbuf_gen[i]++;
    rt_gen++;
    for (int i = 0; i < 6; i++) tex_gen[i]++;
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    st.line_width = 1.0f;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

void vk_exec_init(void) {
    prof = getenv("SAVAGEWIND_VK_PROF") != NULL;
    profd = prof && atoi(getenv("SAVAGEWIND_VK_PROF")) != 2;
    prof_gpu_finish_hook(gp_finish_capture);
    no_dyn_cache = getenv("SAVAGEWIND_VK_NO_DYN_CACHE") != NULL;
    if (prof) {
        prof_up_ns = 0;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 2};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    st_defaults();
    pso_init();
    // The command buffers of every slot, before the recorder thread exists: from then on the pool and the buffers are
    // the recorder's (begun, recorded, ended and submitted in packet order; record.c)
    for (int i = 0; i < SUBS; i++) {
        VkCommandBuffer cbs[2];
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_vk.pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cbs));
        subs[i].main = cbs[0];
        subs[i].upload = cbs[1];
    }
    rec_init();
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
// Snapshot shared state once per presented frame. Ownership is recorded alongside the actual UI draw.
static HudScope hud_scope;
static float hud_mirror_anchor;  // (the HUD_MIRROR scope's marker x in layout units: hud_scale.h; they don't nest)

// (opt set_reuse, exec_desc.c) hud_patch returns false for every constant buffer of this draw without doing anything:
// its tests before it looks at the buffer's bytes or changes anything, in its order (the map capture's 2250x1080
// target, the dialogue's capture crop, then a target that is not the output's)
static uint64_t g_cur_fs_hash;  // (the fragment shader of the draw in progress: defined with the draw code below)
bool vk_exec_hud_quiet(void) {
    NvnTexture *rt = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (!rt) return true;
    if (rt->width == 2250 && rt->height == 1080 && rt->format == 0x3d) return false;  // (map_capture_patch)
    if (hud_scope.kind == UI_LAYOUT_TALK) return false;
    // (the background captures of small windows, cropped on a window that isn't 16:9: the one that fades the right end of
    // the quick menus' row took the left end's, and at 16:10 a box of other background showed there, #1551)
    if (g_cur_fs_hash == UINT64_C(0x90b79e85a3d120e3)) return false;
    const TexBackend *tb = rt->backend;
    return !tb || tb->rs_group != RS_OUT;
}
static bool hud_event_dialogue;
static uint64_t hud_frame = UINT64_MAX, hud_quick_ns;
static bool hud_event, hud_menu, hud_title, hud_loading;
static bool hud_quick;
#define HUD_QUICK_HOLD_NS 500000000ull
static void hud_frame_update(void) {
    uint64_t now = renderer_present_count();
    if (now == hud_frame) return;
    hud_frame = now;
    hud_event = framepace_in_event();
    hud_event_dialogue = hud_dialogue_holds(hud_event_dialogue, hud_event, framepace_dialogue_ui());
    hud_menu = framepace_menu_ui(); hud_title = framepace_title_ui(); hud_loading = framepace_loading_ui();
    uint64_t ns = plat_now_ns();
    if (hud_quick_tracked(g_settings.dynamic_hud ? 0 : g_settings.hud_size, g_settings.hud_edges) && framepace_quick_ui()) hud_quick_ns = ns;
    hud_quick = hud_quick_ns && ns - hud_quick_ns < HUD_QUICK_HOLD_NS;
}
static unsigned hud_kind(void) { return hud_scope.kind & HUD_KIND_MASK; }  // (UI_LAYOUT_*; a HUD part kept whole: its layout's)
static bool hud_owned(void) {
    return hud_kind() == UI_LAYOUT_HUD || hud_kind() == UI_LAYOUT_CONTEXT;
}
static bool hud_native_layout(void) {
    return hud_kind() == UI_LAYOUT_DIALOGUE || hud_kind() == UI_LAYOUT_MENU || hud_kind() == UI_LAYOUT_TALK;
}
static float talk_scale_now(void) {
    if (hud_kind() != UI_LAYOUT_TALK) return 1;
    int ts = g_settings.text_size;
    return ts >= 85 && ts <= 150 && ts != 100 ? (float)ts / 100.0f : 1;
}
// The anchor of a HUD pane centred at c on an axis (0 x, 1 y): a HUD part kept whole gives its own (hud_group_kind)
// The action prompts (DoCommand, the context layout) are one cluster under the middle of the screen: their panes all take
// the middle's anchor across. Each pane took its own zone's, so on a window wider than 16:9 with HUD at edges the end of
// a prompt's bar ("B Get down" at 3840x1600) crossed into the right zone and went off toward the window's edge, a dark
// box left beside the minimap while the rest of the prompt stayed (#1355).
// hud_screen_pane: a pane of the world's markers layout (MainScreen3D_00) that sits on the screen, not on anything in the
// world - the extra stamina wheels by the hearts: HUD at edges takes it with the rest of the HUD (#1479, hud_patch)
static bool hud_screen_pane;
static float hud_anchor_now(float c, float edge, int axis) {
    if (talk_scale_now() != 1) return axis ? -edge : 0;
    if (!axis && hud_kind() == UI_LAYOUT_CONTEXT) return 0;
    if ((hud_scope.kind & HUD_MARKERS) && !hud_screen_pane) return c;  // (on the world: HUD size about its own place, #1479)
    if (!(hud_scope.kind & HUD_GROUP)) return hud_anchor(c, edge);
    return (float)(axis ? hud_group_ay(hud_scope.kind) : hud_group_ax(hud_scope.kind)) * edge;
}
#define HUD_DYNAMIC_HOLD_NS 5000000000ull
static float hud_scale_now(void) {
    hud_frame_update();
    float ts = talk_scale_now();
    if (ts != 1) return ts;
    if (hud_native_layout()) return 1;
    if (!(hud_owned() || !(hud_event || hud_event_dialogue || hud_menu || hud_title || hud_loading))) return 1;
    if (g_settings.dynamic_hud) {
        // The quick selector the full-pouch replacement opens (runtime/quick_replace.c) shows as the D-pad's own does:
        // hidden as exploring HUD, its row of weapons was missing under the incoming item's card
        extern bool quick_replace_active(void);
        // ... and so do the Camera rune's viewfinder (its zoom, shutter and Compendium prompts) and the reticle while Link
        // aims: hidden as exploring HUD, the rune showed no frame or prompts and the bow no reticle
        // (runtime/camera_stealth.c, runtime/hle/input.c input_aiming)
        extern bool rt_camera_rune_active(void), input_aiming(void);
        if (quick_replace_active() || rt_camera_rune_active() || input_aiming())
            return (float)(g_settings.hud_size ? g_settings.hud_size : 100) / 100;
        extern uint64_t rt_link_damage_ns(void);
        uint64_t dmg = rt_link_damage_ns();
        uint64_t now = plat_now_ns();
        // (the action prompts and the names over people are no exploring HUD: nothing said what Link can talk to or open, #1242)
        if (hud_kind() != UI_LAYOUT_CONTEXT && !(hud_scope.kind & HUD_MARKERS) && (!dmg || now < dmg || now - dmg >= HUD_DYNAMIC_HOLD_NS)) return 0;
        return (float)(g_settings.hud_size ? g_settings.hud_size : 100) / 100;
    }
    return (float)g_settings.hud_size / 100;
}
// HUD edge placement follows the recorded layout owner.
static int hud_edges_now(float shape) {
    hud_frame_update();
    if (hud_native_layout() || ((hud_scope.kind & HUD_MARKERS) && !hud_screen_pane)) return 0;  // (the world's markers stay on it, #1479)
    return hud_edge_mode(g_settings.hud_edges, shape, !hud_owned() && hud_menu, !hud_owned() && hud_title,
                         !hud_owned() && hud_loading, !hud_owned() && (hud_event || hud_event_dialogue));
}
// Dock a conversation as one layout, including choices and its close animation.
static float hud_layout_dy(float shape) {
    if (!g_settings.hud_edges || shape >= 1) return 0;
    return hud_kind() == UI_LAYOUT_TALK ? shape - 1 : 0;
}
// Panes whose layout is known (hud_owned: the HUD's, the action prompts') all go with their layout. The strip behind the
// sensor's "Shrine Nearby" is in the prompts' band by its place alone, and stayed there on a taller window while its
// text went to the edge with the rest of the HUD (#1839).
static bool hud_context_native(float shape, float x, float y, float ex, float ey) {
    return !hud_owned() && hud_context_keeps(g_settings.hud_edges && shape < 1, x, y, ex, ey);
}

// HUD at edges leaves a shop's panel where it is: its list, the item's panel and their frames are one 16:9 layout that
// spans the middle, so its top part went to the window's edge without the rest (#599), while the hearts and the rupees
// around it go to the edges as ever. A pane drawn with a shop pane's position (layout units, the translation of the
// draw's model-view matrix) stays. The game's panes are read once a frame and the last SHOP_FRAMES reads are kept: the
// game is a frame or two ahead of the frame drawn, so while the panel slides in its panes were already elsewhere and
// the first moment of it came out split.
#define SHOP_PANES_MAX 512
#define SHOP_FRAMES 4
static bool hud_shop_pane(float x, float y) {
    extern int framepace_shop_panes(float *xy, int max);
    static uint64_t frame = ~0ull;
    static float xy[SHOP_FRAMES][2 * SHOP_PANES_MAX];
    static int n[SHOP_FRAMES], at;
    uint64_t now = renderer_present_count();
    if (now != frame) {
        frame = now, at = (at + 1) % SHOP_FRAMES;
        n[at] = g_settings.hud_edges ? framepace_shop_panes(xy[at], SHOP_PANES_MAX) : 0;
    }
    for (int f = 0; f < SHOP_FRAMES; f++)
        for (int i = 0; i < n[f]; i++)
            if (fabsf(xy[f][2 * i] - x) < 0.01f && fabsf(xy[f][2 * i + 1] - y) < 0.01f) return true;
    return false;
}

// ================================================================== render passes
// (mvec.c) the motion target's slot in the current pass (-1: none), the frame it was last cleared in
static uint64_t mvec_cleared = ~0ull;
static TexBackend *post_image(int i, uint32_t w, uint32_t h, VkFormat f);
// A native-size background capture excludes the map cursor from refraction.
static TexBackend *map_background;
static NvnTexture *map_background_target;
static uint64_t map_background_frame = UINT64_MAX, map_background_main_frame = UINT64_MAX;
static uint64_t map_chrome_frame = UINT64_MAX;
// Gameplay > Mirrored world: the frame the map's terrain was last drawn flipped, and its picture's centre then (its pane's
// x in layout units, and in the 16:9 screen's clip space: hud_patch). Away from the screen's middle while the map slides in
// or out between the slate's pages.
static uint64_t map_mirrored_frame = UINT64_MAX;
static float map_centre, map_centre_clip;
static void map_background_before_cursor(void);
// ... and the HUD minimap's terrain capture, drawn into since it was last flipped (minimap_mirror_capture), its storage,
// whether what it holds is flipped, whether this draw puts it on the HUD, and the frame one did and the picture's
// centre then (its pane's x in layout units, and in the 16:9 screen's clip space: hud_patch)
static NvnTexture *minimap_capture;
// ... and the map zoom blur's targets drawn into since they were last flipped, by storage (map_blur_mirror)
static uint64_t map_blur_written[4];
static uint64_t minimap_capture_addr, minimap_centre_frame = UINT64_MAX;
static bool minimap_capture_flipped, minimap_terrain_draw, map_terrain_draw;  // (map_terrain_draw: the world map's)
static float minimap_centre, minimap_centre_clip;
static bool map_mirror_image(TexBackend *b, int slot);

static VkImageView post_view(TexBackend *d);
// The motion target for a pass writing `depth` (minw x minh: the pass's size): the internal-resolution scene depth's
// size (the largest RS_SCENE depth of the last frame, or of this one when larger: the scene shrinks when the upscaler
// is turned on; its halves and levels get none), NULL for other passes
static TexBackend *mvec_target_img;
static NvnTexture *mvec_depth;  // the scene depth the motion target was last drawn with (mvec_fill)
static TexBackend *mvec_pass_target(NvnTexture *depth, uint32_t minw, uint32_t minh) {
    if (vk_texture_scale_group(depth) != RS_SCENE || (st.rt.has_dview && (st.rt.dview.setmask & 1) && st.rt.dview.base_level))
        return NULL;
    static uint32_t mw, mh, fw, fh;  // (fw x fh: the largest this frame)
    static uint64_t at = ~0ull;
    uint64_t frame = renderer_present_count();
    if (frame != at) {
        if (at != ~0ull && fw) mw = fw, mh = fh;
        at = frame, fw = fh = 0;
    }
    if ((uint64_t)minw * minh > (uint64_t)fw * fh) fw = minw, fh = minh;
    if ((uint64_t)minw * minh > (uint64_t)mw * mh) mw = minw, mh = minh;
    if (minw != mw || minh != mh) return NULL;
    mvec_target_img = post_image(8, mw, mh, VK_FORMAT_R16G16B16A16_SFLOAT);
    rt_jitter_set_size(mw, mh);
    return mvec_target_img;
}
// (debugging) SAVAGEWIND_TRACE_TEX (textures.c): texture write histories
bool vk_trace_tex(NvnTexture *t);
void vk_trace_event(NvnTexture *t, uint64_t key, NvnTexture *const *srcs, int nsrcs, const char *fmt, ...);
void vk_trace_dump(NvnTexture *t);

static int debug_pass_no;

// ---- linear render targets (NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET) go back to guest memory: the CPU reads them.
// BOTW samples its sky into an 8x8 RGBA32F linear target and reads the texels back for its fog and ambient colours
// (and 1x1 / 3x3 ones for exposure); without this it read zeros. After each pass that drew one, its level is copied
// to a host buffer, and once that submission has completed (any wait on the GPU checks) the rows go to the texture's
// storage with its stride.
typedef struct { VkBuffer buf; VmaAllocation mem; const uint8_t *ptr; uint64_t seq, addr, stride, fs, serial, cap; uint32_t row, rows, fmt; } Readback;
// opt readback_keep: a readback's buffer, once its rows are applied, is kept for the next readback that fits (up to
// RB_KEEP of them) instead of being destroyed. Each was a dedicated allocation of its own (VMA: a GEM create, a VA map,
// an mmap, and on destroy a VA unmap, a munmap and a GEM close): BOTW reads back its sky, exposure and other small
// linear targets every frame, 6.6 of them a frame at the castle and 7.6 in Kakariko on the Steam Deck, ~0.6-0.75 ms of
// system calls a frame on the render thread (counted with an LD_PRELOAD wrapper of ioctl, mmap and munmap). The invalidate before the rows are read
// stays: a kept buffer's bytes may still be in the CPU's caches.
// When the list is full, the buffer used least recently goes, not the new one: started with the switch on, the list
// filled during the load with sizes play never asks for, and every readback made a buffer again (800 in 4 s).
#define RB_KEEP 64
static struct { VkBuffer buf; VmaAllocation mem; const uint8_t *ptr; uint64_t cap, used; } rb_kept[RB_KEEP];
static int nrb_kept;
static uint64_t rb_tick;
static uint64_t stat_rb_reused, stat_rb_made;
static uint64_t g_cur_fs_hash;  // (the fragment shader of the draw in progress: defined with the draw code below)
static Readback readbacks[64];
static int nreadbacks;
pthread_mutex_t readback_lock = PTHREAD_MUTEX_INITIALIZER;

// What guest memory held after the last copy back, per linear target, and which image (TexBackend serial) it matches:
// a different hash later means the CPU wrote there, and the image takes those texels before the GPU draws into it
// again (the CPU fills BOTW's height tiles in memory it also has the GPU draw into; copying the whole image back over
// them lost those writes). So does another image: a texture made again at the same memory gets a new one once the old
// one was let go, and it holds nothing yet.
LinearMem linear_mem[64];
int nlinear_mem;
static int linear_mem_find(uint64_t addr, uint64_t size) {  // (readback_lock held)
    for (int i = 0; i < nlinear_mem; i++) if (linear_mem[i].addr == addr && linear_mem[i].size == size) return i;
    if (nlinear_mem == 64) return -1;
    linear_mem[nlinear_mem] = (typeof(linear_mem[0])){addr, size, 0, 0, 0};
    return nlinear_mem++;
}
extern void vk_texture_reload(NvnTexture *t);
extern uint64_t vk_hash_bytes(const void *p, uint64_t n);
static uint64_t linear_target_size(NvnTexture *t) {
    return (t->stride ? t->stride : (uint64_t)t->width * (nvn_format_info(t->format) ? nvn_format_info(t->format)->bpb : 4)) * t->height;
}

// Before a pass draws into linear target t: guest memory -> image when the CPU changed it since the last copy back, or
// when the memory came from another image. BOTW makes the height tiles its collision reads again at the same memory
// as terrain streams in, then draws only part of them: the copy back of a new, empty image put zeros and stale texels
// into the rest, and Link stood in the ground there.
static void linear_target_sync(NvnTexture *t) {
    uint64_t size = linear_target_size(t);
    if (t->addr < GUEST_LO || t->addr + size > GUEST_HI) return;
    uint64_t serial = vk_tex(t, true)->serial;
    pthread_mutex_lock(&readback_lock);
    int n = nlinear_mem, i = linear_mem_find(t->addr, size);
    bool reload = false;
    if (i >= 0 && !linear_mem[i].pending) {  // (a copy back still in flight: the memory is the GPU's until it lands)
        uint64_t h = vk_hash_bytes((const void *)(uintptr_t)t->addr, size);
        reload = i >= n || h != linear_mem[i].hash || serial != linear_mem[i].serial;  // (first use: whatever the CPU put there)
        linear_mem[i].hash = h;
        linear_mem[i].serial = serial;
    }
    pthread_mutex_unlock(&readback_lock);
    if (reload) vk_texture_reload(t);
}

// Whether a copy back from another image is still on its way to linear target t's memory: t's image takes those
// contents before it is drawn into, so they have to land first (begin_pass waits).
static bool linear_target_behind(NvnTexture *t) {
    uint64_t size = linear_target_size(t);
    if (t->addr < GUEST_LO || t->addr + size > GUEST_HI) return false;
    uint64_t serial = vk_tex(t, true)->serial;
    bool behind = false;
    pthread_mutex_lock(&readback_lock);
    for (int i = 0; i < nlinear_mem; i++)
        if (linear_mem[i].addr == t->addr && linear_mem[i].size == size)
            behind = linear_mem[i].pending && linear_mem[i].serial != serial;
    pthread_mutex_unlock(&readback_lock);
    return behind;
}

// ---- SAMPLES_PASSED (ResetCounter / ReportCounter type 1). Every draw between a reset and a report runs inside a
// Vulkan occlusion query; once the submission has completed (readbacks_apply), the report's {samples, timestamp} goes
// to guest memory, as the GPU writes it (nothing before then). Samples are counted in guest pixels (divided by the
// draw's render-target scale). BOTW draws its sun disc that way once a frame (main 0x7000ea74a8: depth tested and
// clamped, no color writes, three result slots in turn) for its sun glare / lens flare. They reported 0 samples: the
// sun counted as hidden. SAVAGEWIND_NO_OCCLUSION_QUERY=1: 0 at once, as before.
#define OQ_SLOTS 1024
#define OQ_RUN 64
static VkQueryPool oq_pool;
static uint32_t oq_next;           // ring position in oq_pool
static uint64_t oq_seq[OQ_SLOTS];  // submission that last used each query
static float oq_scale[OQ_SLOTS];   // render-target scale of its draw (samples per guest pixel)
static bool oq_counting;           // a SAMPLES_PASSED reset is in effect
static uint32_t oq_run[OQ_RUN];    // the queries since that reset
static int oq_nrun;
typedef struct { uint64_t addr, seq, ts; int nq; uint32_t q[OQ_RUN]; } OqReport;
static OqReport oq_reports[32];
static int oq_nreports;

static bool oq_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_NO_OCCLUSION_QUERY") == NULL;
    if (on && !oq_pool) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION,
                                    .queryCount = OQ_SLOTS};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &oq_pool) != VK_SUCCESS) on = 0;
    }
    return on;
}

// Video > Advanced > Lens flare off: the sun's report alone says 0 samples (hidden: no glare, no flare). Every
// other occlusion query still counts: the Sheikah Slate's camera tells whether what it aims at is in sight by them,
// and with all of them at 0 (as Lens flare off was until 0.7.1, and so the Potato preset) it recognized nothing for
// the Compendium (#1397, #1276). The sun's is told by where it was reported from (1.9.0: the occlusion query's report,
// called from the sun's update; cmdbuf.c keeps the two return addresses).
static bool report_is_sun(const CmdRec *r) {
    return g_game_version && !strcmp(g_game_version, "1.9.0") && r->x[2] == 0x7000fbb1f4ull && r->x[3] == 0x7000fb7c94ull;
}

static void oq_apply(void) {  // (readback_lock held) reports whose submission completed: their counts to guest memory
    if (!oq_nreports) return;
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < oq_nreports; i++) {
        OqReport *p = &oq_reports[i];
        if (p->seq > done) { oq_reports[k++] = *p; continue; }
        double sum = 0;
        for (int j = 0; j < p->nq; j++) {
            uint64_t v = 0;
            if (vkGetQueryPoolResults(g_vk.dev, oq_pool, p->q[j], 1, sizeof v, &v, sizeof v, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                sum += v / (double)oq_scale[p->q[j]];
        }
        static int nlog, logon = -1;
        if (logon < 0) logon = getenv("SAVAGEWIND_LOG_OCCLUSION") ? atoi(getenv("SAVAGEWIND_LOG_OCCLUSION")) : 0;
        if (nlog < logon) { nlog++; LOG("[oq] %d queries: %.0f samples -> %llx\n", p->nq, sum, (unsigned long long)p->addr); }
        kernel_watch_write("ReportCounter", p->addr, 16);
        hc_cpu_wrote(p->addr, 16);
        uint64_t *out = (uint64_t *)(uintptr_t)p->addr;
        out[0] = (uint64_t)(sum + 0.5);
        out[1] = p->ts;
    }
    oq_nreports = k;
}

static void readbacks_apply(void) {
    pthread_mutex_lock(&readback_lock);
    oq_apply();
    if (nreadbacks) {
        uint64_t done = vk_completed_seq();
        bool wrote = false;
        int k = 0;
        for (int i = 0; i < nreadbacks; i++) {
            Readback *r = &readbacks[i];
            if (r->seq > done) { readbacks[k++] = *r; continue; }
            kernel_watch_write("linear render target", r->addr, r->stride * r->rows);
            vmaInvalidateAllocation(g_vk.vma, r->mem, 0, VK_WHOLE_SIZE);  // (see below)
            hc_cpu_wrote(r->addr, r->stride * r->rows);
            static int dump = -1;  // (debugging) SAVAGEWIND_DUMP_LINEAR=1: the first copies of each target as raw files
            if (dump < 0) dump = getenv("SAVAGEWIND_DUMP_LINEAR") != NULL;
            if (dump) {
                static struct { uint64_t addr; int n; } dumped[32];
                int d = 0;
                while (d < 32 && dumped[d].addr && dumped[d].addr != r->addr) d++;
                if (d < 32 && dumped[d].n < 3) {
                    dumped[d].addr = r->addr;
                    char path[160];
                    snprintf(path, sizeof path, "build/linrt_%llx_%u_%ux%u_f%x.raw", (unsigned long long)r->addr, dumped[d].n++,
                             r->row, r->rows, r->fmt);
                    FILE *f = fopen(path, "wb");
                    if (f) { fwrite(r->ptr, 1, (size_t)r->row * r->rows, f); fclose(f); }
                    LOG("[vk] linear render target %llx (last fs %016llx) saved as %s\n", (unsigned long long)r->addr,
                        (unsigned long long)r->fs, path);
                }
            }
            static int lexp = -1;  // (debugging) SAVAGEWIND_LOG_EXPOSURE=1: small RGBA32F targets (exposure) as read back
            if (lexp < 0) lexp = getenv("SAVAGEWIND_LOG_EXPOSURE") != NULL;
            if (lexp && r->fmt == 0x2e && (uint64_t)r->row * r->rows <= 9 * 16) {
                static struct { uint64_t addr, n; } seen[16];
                int d = 0;
                while (d < 15 && seen[d].addr && seen[d].addr != r->addr) d++;
                seen[d].addr = r->addr;
                const float *f = (const float *)r->ptr;
                bool odd = false;
                for (int j = 0; j < 4; j++) odd |= !isfinite(f[j]) || fabsf(f[j]) > 1e4f;
                if (odd || seen[d].n++ % 120 == 0)
                    LOG("[exposure] %llx seq %llu: %g %g %g %g%s\n", (unsigned long long)r->addr, (unsigned long long)r->seq,
                        f[0], f[1], f[2], f[3], odd ? "  <- odd" : "");
            }
            // (the invalidate above: host-cached memory need not be coherent - Mali-G610's isn't - and VMA hands out the
            // memory of earlier readbacks again, whose bytes the CPU's caches could still hold. BOTW draws four linear
            // targets and reads them back together every ~10 s; on Mali the water lost its sky reflection for a frame at
            // that same rate.)
            // (once for them all: the helper threads are done with the memory before the first write, and the copies
            // made of it are dropped after the last one, below. The game's thread comes here too, from nvnSyncWait,
            // while the render thread records: with the generation raised before the write, a copy made in between
            // kept the old bytes for the rest of the list.)
            if (!wrote) { mvec_sync(); tex_async_drain(); wrote = true; }
            for (uint32_t y = 0; y < r->rows; y++)
                memcpy((void *)(uintptr_t)(r->addr + y * r->stride), r->ptr + (uint64_t)y * r->row, r->row);
            if (OPT_ON(READBACK_KEEP)) {
                int slot = nrb_kept < RB_KEEP ? nrb_kept++ : -1;
                if (slot < 0) {  // (full: the least recently used one goes)
                    slot = 0;
                    for (int j = 1; j < RB_KEEP; j++)
                        if (rb_kept[j].used < rb_kept[slot].used) slot = j;
                    vmaDestroyBuffer(g_vk.vma, rb_kept[slot].buf, rb_kept[slot].mem);
                }
                rb_kept[slot].buf = r->buf, rb_kept[slot].mem = r->mem, rb_kept[slot].ptr = r->ptr, rb_kept[slot].cap = r->cap;
                rb_kept[slot].used = ++rb_tick;
            } else {
                vmaDestroyBuffer(g_vk.vma, r->buf, r->mem);
            }
            int m = linear_mem_find(r->addr, r->stride * r->rows);
            if (m >= 0) {
                if (linear_mem[m].pending > 0) linear_mem[m].pending--;
                linear_mem[m].hash = vk_hash_bytes((const void *)(uintptr_t)r->addr, r->stride * r->rows);
                linear_mem[m].serial = r->serial;
            }
        }
        nreadbacks = k;
        if (wrote) __atomic_fetch_add(&gcopy_gen, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&readback_lock);
}

static void readback_schedule(VkCommandBuffer cb, NvnTexture *t, const NvnTextureView *v, bool has_view) {
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_NO_LINEAR_READBACK") != NULL;  // (A/B tests)
    TexBackend *b = t->backend;
    const FormatInfo *fi = nvn_format_info(t->format);
    if (off || !b || !b->image || !fi || !fi->bpb || fi->bpb == 3 || fi->bw != 1 || b->samples > 1 || b->scalable || b->depth > 1 ||
        (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || b->format != vk_format(t->format))
        return;
    uint32_t lv = has_view && (v->setmask & 1) ? v->base_level : 0, ly = has_view && (v->setmask & 2) ? v->min_layer : 0;
    if (lv || ly) return;  // (linear targets have one level and one layer)
    uint32_t w = b->width, h = b->height, row = w * fi->bpb;
    uint64_t stride = t->stride ? t->stride : row;
    if (stride < row || t->addr < GUEST_LO || t->addr + stride * h > GUEST_HI) return;
    {
        static uint64_t seen[16];
        static int nseen;
        bool known = false;
        for (int i = 0; i < nseen; i++) known |= seen[i] == t->addr;
        if (!known && nseen < 16) {
            seen[nseen++] = t->addr;
            LOG("[vk] linear render target %ux%u format %#x stride %llu at %llx: copied back to guest memory\n", w, h, t->format,
                (unsigned long long)stride, (unsigned long long)t->addr);
        }
    }
    pthread_mutex_lock(&readback_lock);
    if (nreadbacks == 64) { pthread_mutex_unlock(&readback_lock); return; }
    Readback *r = &readbacks[nreadbacks];
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (uint64_t)row * h, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    int kept = -1;  // (opt readback_keep) the smallest kept buffer it fits in, at most 4x its size
    if (OPT_ON(READBACK_KEEP))
        for (int i = 0; i < nrb_kept; i++)
            if (rb_kept[i].cap >= bi.size && rb_kept[i].cap <= 4 * bi.size + 4096 && (kept < 0 || rb_kept[i].cap < rb_kept[kept].cap)) kept = i;
    if (kept >= 0) {
        r->buf = rb_kept[kept].buf, r->mem = rb_kept[kept].mem, r->ptr = rb_kept[kept].ptr, r->cap = rb_kept[kept].cap;
        rb_kept[kept] = rb_kept[--nrb_kept];
        stat_rb_reused++;
    } else {
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &r->buf, &r->mem, &info) != VK_SUCCESS) { pthread_mutex_unlock(&readback_lock); return; }
        r->ptr = info.pMappedData;
        r->cap = bi.size;
        stat_rb_made++;
    }
    {
        static uint64_t t0;
        uint64_t now = SDL_GetTicksNS();
        if (!t0) t0 = now;
        if (now - t0 > 4000000000ull && OPT_ON(READBACK_KEEP)) {
            LOG("[vk] readback_keep: %llu readbacks into kept buffers, %llu buffers made, %d kept (4 s)\n",
                (unsigned long long)stat_rb_reused, (unsigned long long)stat_rb_made, nrb_kept);
            stat_rb_reused = stat_rb_made = 0;
            t0 = now;
        }
    }
    r->seq = vk_pending_seq();
    r->addr = t->addr;
    r->stride = stride;
    r->row = row;
    r->rows = h;
    r->fmt = t->format;
    r->fs = g_cur_fs_hash;
    r->serial = b->serial;
    nreadbacks++;
    {   // (GPU_OVERLAP) a target not read back within the last 16 frames (a photo; not the sky / exposure ones, read
        // every frame or in turns: 8 128x128 targets one after another): the wait on this submission is a real one,
        // so the game reads this frame's pixels. The table of water materials (readback_wait.h) is waited for too,
        // whenever the game reads it: one read a frame late gave each material another one's colours, and the water
        // stayed milky white until the next load (#362, #332, #1476). And any tiny target while the loading screen is
        // up, where waiting costs no frames, in case another game version draws that table with another shader.
        // Not the other tiny ones during play (exposure, sky light): they change little from a frame to the next.
        // Waiting for their first 30 reads whenever an event started or ended, or one came into view, held the CPU
        // back until the GPU was done, 60 frames in a row: an item get or a chest fell from 125 to 55 fps, twice, and
        // turning the camera did it too (#1595).
        // SAVAGEWIND_VK_WAIT_TINY_READBACKS=<n>: the first n reads after a load as well (-1: always).
        extern uint64_t vk_frame_counter(void);
        extern bool framepace_loading_ui(void);
        static ReadbackSeen seen[READBACK_SEEN];
        static int tiny_wait = -2;
        if (tiny_wait == -2) tiny_wait = getenv("SAVAGEWIND_VK_WAIT_TINY_READBACKS") ? atoi(getenv("SAVAGEWIND_VK_WAIT_TINY_READBACKS")) : 0;
        bool wait = readback_wait(seen, r->addr, vk_frame_counter(), w * h, ps.fs, framepace_loading_ui(), tiny_wait);
        if (wait) {
            pthread_mutex_lock(&seq_lock);
            if (r->seq > oneshot_seq) oneshot_seq = r->seq;
            pthread_mutex_unlock(&seq_lock);
        }
    }
    int m = linear_mem_find(r->addr, stride * h);
    if (m >= 0) linear_mem[m].pending++;
    pthread_mutex_unlock(&readback_lock);
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferRowLength = w, .bufferImageHeight = h, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {w, h, 1}};
    rec_CmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, r->buf, 1, &c);
}

// (g_vk.feedback_layout) A target between GENERAL and ATTACHMENT_FEEDBACK_LOOP_OPTIMAL, the layout a pass that
// samples it while writing it needs without VK_KHR_unified_image_layouts. Whole image: the draws may sample other
// levels or layers of it than the pass writes (texture_info names the layout in their descriptors).
static void feedback_layout_move(VkCommandBuffer cb, TexBackend *b, bool to_loop) {
    VkImageLayout g = VK_IMAGE_LAYOUT_GENERAL, l = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                .oldLayout = to_loop ? g : l, .newLayout = to_loop ? l : g,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .image = b->image,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    rec_CmdPipelineBarrier2(cb, &di);
    b->in_feedback_layout = to_loop;
}

// Whether a view of format f may be sampled with depth comparison (a shadow sampler): its format features in Vulkan
// 1.3 (VkFormatProperties3) carry SAMPLED_IMAGE_DEPTH_COMPARISON. Depth formats do; colour formats may not (an RTX
// 3060 gives it to neither R16_UNORM nor R32_SFLOAT, nor does AMD). SAVAGEWIND_DEPTH_TWIN_ALL=1: taken as missing for
// every colour format (test).
static bool format_depth_compare(VkFormat f) {
    static VkFormat known[16];
    static int8_t ok[16];
    static int n;
    for (int i = 0; i < n; i++)
        if (known[i] == f) return ok[i];
    VkFormatProperties3 p3 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &p3};
    // (VkFormatProperties3 is Vulkan 1.3's: a 1.2 driver is not asked and gets the copy that is always right)
    if (!g_vk.api12) vkGetPhysicalDeviceFormatProperties2(g_vk.phys, f, &p2);
    bool r = (p3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT) != 0;
    if (getenv("SAVAGEWIND_DEPTH_TWIN_ALL")) r = false;
    if (n < 16) known[n] = f, ok[n++] = r;
    LOG("[shadow] format %d under a shadow sampler: depth comparison %s\n", f, r ? "supported" : "not supported");
    return r;
}

// Colour images sampled with depth comparison (a shadow sampler). BOTW does that with the sun cascades' half-size R16
// copy (water, terrain and the other forward-shaded surfaces, at Shadow resolution Console) and with a 4x4 R32_SFLOAT
// array some compute passes get in their shadow slot. Where the format lacks the feature (above) that is undefined
// (VUID-vkCmd{Draw,DrawIndexed,Dispatch}-None-06479) and may read as wrong shadows (#59, AMD). Such an image gets a
// depth twin of the same size and values (R16_UNORM -> D16_UNORM, R32_SFLOAT -> D32_SFLOAT: the same bits), copied
// through a buffer outside any render pass, and its shadow readers sample the twin:
// - the shadow copy: after every pass that draws into it (depth_twin_after_pass, from vk_end_pass);
// - in a compute pass: right before the dispatch, which is outside any render pass (depth_twin_sample).
// A draw reads the twin as the last such pass left it. SAVAGEWIND_NO_DEPTH_TWIN=1: off (the colour image, as before).
typedef struct {
    uint64_t serial;  // (the source image: TexBackend.serial)
    VkImage img;
    VmaAllocation mem;
    VkImageView view[2];  // 2D, 2D array
    uint32_t w, h, layers;
    VkFormat fmt;
    bool filled;  // (every layer has been copied at least once: single layers may be brought up to date alone)
    uint64_t wgen;  // (the source's TexBackend.wgen when all of it was last copied; 0: not known)
} DepthTwin;
static DepthTwin depth_twins[8];
static unsigned depth_twin_next;

static bool depth_twin_off(void) {
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_NO_DEPTH_TWIN") != NULL;
    return off;
}

static VkFormat depth_twin_format(const TexBackend *b) {
    if (!b || !b->image || (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || b->samples > 1 || b->depth > 1) return VK_FORMAT_UNDEFINED;
    VkFormat df = b->format == VK_FORMAT_R32_SFLOAT ? VK_FORMAT_D32_SFLOAT
                : b->format == VK_FORMAT_R16_UNORM  ? VK_FORMAT_D16_UNORM : VK_FORMAT_UNDEFINED;
    return df && !format_depth_compare(b->format) ? df : VK_FORMAT_UNDEFINED;
}

static DepthTwin *depth_twin_find(const TexBackend *b) {
    uint32_t layers = b->layers ? b->layers : 1;
    for (int i = 0; i < 8; i++) {
        DepthTwin *t = &depth_twins[i];
        if (t->img && t->serial == b->serial && t->w == b->width && t->h == b->height && t->layers == layers) return t;
    }
    return NULL;
}

// b's twin (made the first time) with b's current contents copied into it; cb is outside any render pass.
// mask: the layers that changed since the twin was last brought up to date (bit per layer; ~0: all of them). A twin
// that was never filled takes all of them whatever the mask says.
static DepthTwin *depth_twin_update_layers(VkCommandBuffer cb, TexBackend *b, uint32_t mask) {
    VkFormat df = depth_twin_format(b);
    if (depth_twin_off() || !df) return NULL;
    uint32_t bpp = df == VK_FORMAT_D32_SFLOAT ? 4 : 2, layers = b->layers ? b->layers : 1;
    uint64_t bytes = (uint64_t)b->width * b->height * layers * bpp;
    if (bytes > (64u << 20)) return NULL;
    // one staging buffer for every copy, grow-only (one it replaces may still be in use by the pending submission: it
    // stays allocated, a few times at most)
    static VkBuffer buf;
    static VmaAllocation bmem;
    static uint64_t cap;
    if (bytes > cap) {
        uint64_t want = cap ? cap * 2 : 1u << 16;
        while (want < bytes) want *= 2;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = want,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo bai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkBuffer nb;
        VmaAllocation nm;
        if (vmaCreateBuffer(g_vk.vma, &bi, &bai, &nb, &nm, NULL) != VK_SUCCESS) return NULL;
        buf = nb, bmem = nm, cap = want;
    }
    DepthTwin *t = depth_twin_find(b);
    if (!t) {
        t = &depth_twins[depth_twin_next++ & 7];
        if (t->img) {
            for (int k = 0; k < 2; k++)
                if (t->view[k]) vk_defer_view(t->view[k]);
            vk_defer_image(t->img, t->mem);
        }
        *t = (DepthTwin){.serial = b->serial, .w = b->width, .h = b->height, .layers = layers, .fmt = df};
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = df,
                                .extent = {b->width, b->height, 1}, .mipLevels = 1, .arrayLayers = layers,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &t->img, &t->mem, NULL) != VK_SUCCESS) {
            *t = (DepthTwin){0};
            return NULL;
        }
        for (int k = 0; k < 2; k++) {
            VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img,
                                        .viewType = k ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, .format = df,
                                        .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, k ? layers : 1}};
            if (vkCreateImageView(g_vk.dev, &vi, NULL, &t->view[k]) != VK_SUCCESS) t->view[k] = VK_NULL_HANDLE;
        }
        static int nlog;
        if (nlog++ < 8)
            LOG("[shadow] a %ux%ux%u %s image sampled with depth comparison: through a %s copy\n", b->width, b->height,
                layers, bpp == 4 ? "R32_SFLOAT" : "R16_UNORM", bpp == 4 ? "D32" : "D16");
    }
    uint32_t all = layers >= 32 ? ~0u : (1u << layers) - 1;
    if (!t->filled || layers > 32) mask = all;
    mask &= all;
    if (!mask) return t;
    if (mask != all) {
        // Some layers only: each its own copy region and its own piece of the twin (the other layers keep their
        // contents: their layout is not touched)
        VkBufferImageCopy rs[32];
        VkImageMemoryBarrier2 ibs[32];
        uint32_t n = 0;
        uint64_t layer_bytes = (uint64_t)b->width * b->height * bpp;
        for (uint32_t l = 0; l < layers; l++) {
            if (!(mask >> l & 1)) continue;
            rs[n] = (VkBufferImageCopy){.bufferOffset = n * layer_bytes, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, l, 1},
                                        .imageExtent = {b->width, b->height, 1}};
            ibs[n] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                             .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = 0,
                                             .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                             .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                             .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                             .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                             .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = t->img,
                                             .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, l, 1}};
            n++;
        }
        VkMemoryBarrier2 p0 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
        VkDependencyInfo pd0 = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &p0,
                                .imageMemoryBarrierCount = n, .pImageMemoryBarriers = ibs};
        rec_CmdPipelineBarrier2(cb, &pd0);
        rec_CmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, buf, n, rs);
        VkMemoryBarrier2 p1 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
        VkDependencyInfo pd1 = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &p1};
        rec_CmdPipelineBarrier2(cb, &pd1);
        for (uint32_t i = 0; i < n; i++) rs[i].imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        rec_CmdCopyBufferToImage(cb, buf, t->img, VK_IMAGE_LAYOUT_GENERAL, n, rs);
        VkMemoryBarrier2 p2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo pd2 = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &p2};
        rec_CmdPipelineBarrier2(cb, &pd2);
        t->wgen = 0;  // (the other layers as they were: whether they are b's now is not known)
        return t;
    }
    VkBufferImageCopy r = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers},
                           .imageExtent = {b->width, b->height, 1}};
    VkMemoryBarrier2 m0 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = 0,
                                .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .image = t->img, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, layers}};
    VkDependencyInfo d0 = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &m0,
                           .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    rec_CmdPipelineBarrier2(cb, &d0);  // (the source's writes, and the twin's earlier readers, before the copies)
    rec_CmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &r);
    VkMemoryBarrier2 m1 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
    VkDependencyInfo d1 = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &m1};
    rec_CmdPipelineBarrier2(cb, &d1);
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    rec_CmdCopyBufferToImage(cb, buf, t->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    VkMemoryBarrier2 m2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo d2 = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &m2};
    rec_CmdPipelineBarrier2(cb, &d2);  // (the twin for its readers; the buffer and the source for later writes)
    t->filled = true;
    t->wgen = b->wgen;
    return t;
}
static DepthTwin *depth_twin_update(VkCommandBuffer cb, TexBackend *b) { return depth_twin_update_layers(cb, b, ~0u); }

// The shadow copy is three layers, each drawn by a pass of its own, one after the other. Copying the whole image to
// its twin after each of them was nine layer copies and nine barriers a frame for three layers of new contents
// (0.77 ms of the Steam Deck's GPU). The layers the passes drew are collected instead and copied once, before the
// first thing that is not another pass into the same copy: the next pass (begin_pass), a dispatch, a submission.
// (OPT SHADOW_TWIN_LAYER off: the whole image after every pass, as before.)
static NvnTexture *pass_twin_tex;  // (the texture ps.twin is the image of: the shadow copy the pass in progress draws into)
static uint32_t pass_twin_mask;  // (the layers its target view covers; ~0: all)
static NvnTexture *twin_pending;  // (the texture, not its image: the image is looked up again when the copy is made)
static uint32_t twin_pending_mask;
static void depth_twin_flush(void) {
    if (!twin_pending) return;
    TexBackend *b = twin_pending->backend;
    uint32_t mask = twin_pending_mask;
    twin_pending = NULL, twin_pending_mask = 0;
    if (b) depth_twin_update_layers(vk_cmd(), b, mask);
}
static void depth_twin_after_pass(VkCommandBuffer cb) {
    if (ps.twin) {
        if (!OPT_ON(SHADOW_TWIN_LAYER) || !pass_twin_tex) {
            depth_twin_flush();
            depth_twin_update(cb, ps.twin);
        } else {
            if (twin_pending && twin_pending != pass_twin_tex) depth_twin_flush();
            twin_pending = pass_twin_tex;
            twin_pending_mask |= pass_twin_mask;
        }
    }
    ps.twin = NULL;
    pass_twin_tex = NULL;
    pass_twin_mask = 0;
}
// (begin_pass, the last pass ended: the pending layers go now unless the pass that begins draws another of them)
static void depth_twin_before_pass(const NvnTexture *color0) {
    if (twin_pending && color0 != twin_pending) depth_twin_flush();
}

// The view a shadow sampler of the shader's textype reads for colour image b: its depth twin, or VK_NULL_HANDLE (b's
// own). update: bring the twin up to date first (a compute pass: outside any render pass).
static VkImageView depth_twin_sample(TexBackend *b, int textype, bool update) {
    if (depth_twin_off() || (textype != TEXTYPE_2D && textype != TEXTYPE_2D_ARRAY) || !depth_twin_format(b))
        return VK_NULL_HANDLE;
    DepthTwin *t = depth_twin_find(b);
    // (opt twin_gen) nothing wrote b since all of it was last copied: the twin holds its texels already, no copy and
    // none of its barriers (BOTW's compute shaders all have a 4x4 R32 shadow array that hardly changes)
    if (update && OPT_ON(TWIN_GEN) && t && t->filled && t->wgen == b->wgen) stat_twin_kept++;
    else if (update) t = depth_twin_update(vk_cmd(), b), stat_twin_copied++;
    return t ? t->view[textype == TEXTYPE_2D_ARRAY ? 1 : 0] : VK_NULL_HANDLE;
}
// ---- Color targets a pass never draws into, left out of it (Mali-G610 / tilers; SAVAGEWIND_VK_DETACH=0: off, 1: on
// elsewhere too). A tiler loads every attachment into tile memory when a pass begins and stores it all back when it
// ends: BOTW's lighting passes keep the whole G-buffer bound (6-8 full-screen targets, channel masks off) and draw
// into one of them, ~20 MB moved per pass for nothing. Which targets a pass writes is known only once its draws have
// run, so it is remembered per pass (its targets, views and first fragment shader) and the next time that pass begins
// the others are left out. A draw that would write one of them ends the pass first (the next one has it attached and
// the memory remembers it), so a wrong guess costs a pass, not a picture. Left out, a target the pass samples is read
// as the texture it then is (no snapshot copy).
#define DET_TAB 8192
static struct { uint64_t key; uint8_t written; bool used; } det_tab[DET_TAB];
static uint64_t stat_det_miss;
static uint64_t stat_frag_barriers, stat_frag_restarts;
static int det_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SAVAGEWIND_VK_DETACH");
        on = e ? atoi(e) != 0 : g_vk.is_mali;
        LOG("[vk] color targets a pass doesn't draw into left out of it: %s\n", on ? "on" : "off");
    }
    return on;
}
static uint64_t det_key(void) {
    uint64_t h = 1469598103934665603ull;
    const uint8_t *p = (const uint8_t *)&st.rt;
    for (size_t i = 0; i < sizeof st.rt; i++) h = (h ^ p[i]) * 1099511628211ull;
    return (h ^ g_cur_fs_hash) * 0x9E3779B97F4A7C15ull | 1;
}
static uint8_t det_predict(uint64_t key) {  // the color slots to leave out of a pass with this key
    if (!det_on() || fbk.det_no_next) return 0;
    uint32_t slot = (uint32_t)(key >> 40) & (DET_TAB - 1);
    if (!det_tab[slot].used || det_tab[slot].key != key) return 0;
    uint8_t present = 0;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i]) present |= (uint8_t)(1u << i);
    uint8_t out = (uint8_t)(present & ~det_tab[slot].written);
    if (out == present && !st.rt.depth) return 0;  // (never all of them: a pass with nothing attached is skipped, ps.void_)
    return out;
}
static void det_note(uint64_t key, uint8_t written) {
    uint32_t slot = (uint32_t)(key >> 40) & (DET_TAB - 1);
    if (det_tab[slot].used && det_tab[slot].key == key) det_tab[slot].written |= written;
    else { det_tab[slot].key = key; det_tab[slot].written = written; det_tab[slot].used = true; }
}
// The slots left out of the pass the next draw lands in (the open one, or the one about to begin)
static uint8_t det_current(void) { return ps.open && !st.rt_dirty ? ps.detached : det_predict(det_key()); }
static uint64_t det_current_key(void) { return ps.open && !st.rt_dirty ? ps.key : det_key(); }

static void vk_end_pass_at(int line);
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static void vk_end_pass_at(int line) {
    // (opt cascade_clear_all) whoever ends the pass, but for the next pass or a submission, records other work next
    // (or, outside a pass, would: every such path calls this first)
    if (__builtin_expect(cca.chain, 0) && !cca.benign_end) cca_end("other work after a pass of the chain");
    if (!ps.open) return;
    if (prof && line < 4096) prof_end_line[line]++;
    if (prof_enabled() && line < 4096) {  // (the profiler) passes ended, by the line that ended them
        static ProfSite end_site[4096];
        if (!end_site[line].id) {
            char nm[40];
            snprintf(nm, sizeof nm, "pass ended at exec.c:%d", line);
            end_site[line].id = prof_site_dyn(nm);
        }
        prof_acc_add_gen(prof_generation(), &end_site[line], 0);
    }
    if (!ps.void_) rec_CmdEndRendering(vk_cmd());
    ps.open = false;
    ps.void_ = false;
    if (det_on()) det_note(ps.key, fbk.det_written);
    for (int i = 0; i < ps.nfbl; i++) feedback_layout_move(vk_cmd(), ps.fbl[i], false);
    ps.nfbl = 0;
    for (int i = 0; i < ps.nblock; i++) vk_block_flush(vk_cmd(), ps.block[i]);
    ps.nblock = 0;
    depth_twin_after_pass(vk_cmd());  // (the shadow copy just drawn: its depth twin)
    if (ps.nlinear) barr.other = true;  // (copies to memory)
    for (int i = 0; i < ps.nlinear; i++) readback_schedule(vk_cmd(), ps.linear[i], &ps.linear_view[i], ps.linear_has_view[i]);
    ps.nlinear = 0;
    // (debug frame) what the pass drew: its targets, as begin_pass recorded them (st.rt may name the next pass's)
    if (g_debug_frame && ps.dbg_n && ps.dbg[0] && ps.dbg[0]->backend) {
        char path[256];
        static uint64_t debug_pass_frame = ~0ull;
        static int multi = -1;
        if (multi < 0) multi = getenv("SAVAGEWIND_DEBUG_FRAMES") != NULL;
        if (multi && renderer_present_count() != debug_pass_frame) { debug_pass_frame = renderer_present_count(); debug_pass_no = 0; }
        if (multi) snprintf(path, sizeof path, "build/pass_%llu_%03d.png", (unsigned long long)debug_pass_frame, debug_pass_no++);
        else snprintf(path, sizeof path, "build/pass_%03d.png", debug_pass_no++);
        LOG("[pass] %s: %d targets, %d draws\n", path, ps.dbg_n, ps.dbg_draws);
        // a frame saves hundreds of images (minutes, the window stalls meanwhile): SAVAGEWIND_DEBUG_PASS_FROM=<n> /
        // SAVAGEWIND_DEBUG_PASS_TO=<n> save only those passes, SAVAGEWIND_DEBUG_MAIN_ONLY only each pass's first target
        static int from = -1, to = -1, main_only = -1;
        if (from < 0) from = getenv("SAVAGEWIND_DEBUG_PASS_FROM") ? atoi(getenv("SAVAGEWIND_DEBUG_PASS_FROM")) : 0;
        if (to < 0) to = getenv("SAVAGEWIND_DEBUG_PASS_TO") ? atoi(getenv("SAVAGEWIND_DEBUG_PASS_TO")) : 1 << 30;
        if (main_only < 0) main_only = getenv("SAVAGEWIND_DEBUG_MAIN_ONLY") != NULL;
        if (debug_pass_no - 1 < from || debug_pass_no - 1 > to) return;
        renderer_save_texture_tex(ps.dbg[0]->backend, path);
        for (int i = 1; i < ps.dbg_n && !main_only; i++) {  // the other targets of a multi-target pass: pass_NNN_c<i>.png
            if (!ps.dbg[i] || !ps.dbg[i]->backend) continue;
            char p2[300];
            snprintf(p2, sizeof p2, "%.*s_c%d.png", (int)strlen(path) - 4, path, i);
            renderer_save_texture_tex(ps.dbg[i]->backend, p2);
        }
    }
}

uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }

static void pass_clear_fold_apply(PassClearFold *const st,
                                  const VkRect2D rc,
                                  const uint32_t minw, const uint32_t minh,
                                  VkRenderingAttachmentInfo *const ca,
                                  const uint32_t ncolor,
                                  VkRenderingAttachmentInfo *const da,
                                  VkRenderingAttachmentInfo *const sa)
{
    bool fold_c = false, fold_d = false, fold_s = false;

    if (st->want &&
        rc.offset.x <= 0 && rc.offset.y <= 0 &&
        rc.extent.width >= minw && rc.extent.height >= minh) {
        const int ci = st->idx;

        /* All three decisions are taken before any attachment is mutated. */
        fold_c = ci >= 0 && ci < (int)ncolor && ca[ci].imageView &&
                 ca[ci].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD;
        fold_d = st->d && da && da->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD;
        fold_s = st->s && sa && sa->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD;

        if (fold_c) {
            ca[ci].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            memcpy(ca[ci].clearValue.color.float32, st->val, sizeof st->val); /* 16 bytes */
        }
        if (fold_d) {
            da->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            da->clearValue.depthStencil.depth = st->dval;
        }
        if (fold_s) {
            sa->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            sa->clearValue.depthStencil.stencil = st->sval;
        }
    }

    st->c = fold_c;
    st->d = fold_d;
    st->s = fold_s;
}

static VkRect2D scissor_rect(void);
// ---- (opt cascade_clear_all, see cca above) the image's history: frames in a row whose chain cleared every layer
static CcaHist *cca_hist(const TexBackend *b, uint64_t serial, bool make) {
    for (int i = 0; i < cca.nhist; i++)
        if (cca.hist[i].b == b && cca.hist[i].serial == serial) return &cca.hist[i];
    if (!make) return NULL;
    int i = 0;
    if (cca.nhist < 4) i = cca.nhist++;
    else  // (full: the one good longest ago goes; it starts again from no history)
        for (int k = 1; k < 4; k++) if (cca.hist[k].good_frame < cca.hist[i].good_frame) i = k;
    cca.hist[i] = (CcaHist){.b = b, .serial = serial};
    return &cca.hist[i];
}
// The chain ends (why: what ended it). Its frame counts as one of the image's good ones if every layer had its own clear
// in it; layers cleared early still waiting for theirs make it a broken one.
static void cca_end(const char *why) {
    if (!cca.chain) return;
    cca.chain = false;
    cca.layer = -1;
    CcaHist *h = cca_hist(cca.b, cca.serial, true);
    if (cca.seen == cca.all && !cca.mixed && !cca.dirty && !cca.spec) {
        if (h->good_frame != cca.frame || !h->streak) h->streak = h->good_frame + 1 == cca.frame && h->streak ? h->streak + 1 : 1;
        h->good_frame = cca.frame;
        static int nlog;
        if (h->streak == 1 && nlog++ < 8)
            LOG("[vk] cascade_clear_all: frame %llu, every layer of a %ux%u depth image of %u layers cleared in one chain of passes "
                "(value %g)%s\n", (unsigned long long)cca.frame, cca.w, cca.h, cca.layers, (double)cca.dval,
                cca.dval == 0.0f || cca.dval == 1.0f ? "" : ": not 0 or 1, which RADV does not fast-clear here; left alone");
    } else {
        h->streak = 0;
    }
    if (cca.spec) {
        stat_cca_broken++;
        h->misses++;
        h->hold_until = h->misses >= 3 ? UINT64_MAX : cca.frame + 600;
        static int nlog;
        if (nlog++ < 20)
            LOG("[vk] cascade_clear_all: frame %llu, the chain of passes into a %ux%u depth image of %u layers ended (%s) with "
                "layers %#x cleared early before their own clears came (layers cleared by the game %#x): this frame may "
                "differ where they are read before that; the image is held off %s\n",
                (unsigned long long)cca.frame, cca.w, cca.h, cca.layers, why, cca.spec, cca.seen,
                h->misses >= 3 ? "for good (3 times)" : "for 600 frames");
    }
    cca.spec = cca.pending = 0;
}
// At each of its call sites: whether the switch is on; state made under another value, or in another frame, is dropped
static bool cca_sync(void) {
    int on = OPT_VAL(CASCADE_CLEAR_ALL);
    if (on != cca.opt) {
        cca_end("the switch was flipped");
        cca.nhist = 0;  // (no history from before the flip is trusted)
        cca.opt = on;
    }
    if (cca.chain && cca.frame != renderer_present_count()) cca_end("the frame ended");
    return on && !g_vk.is_mali;  // (Mali: its snapshots of targets are not told about the other layers)
}
// The bound depth target if a pass into it can be one of a chain: no colour target bound, a depth-only image (no stencil)
// of 2 to 32 layers, one level, one sample. *layer: the one layer the pass draws into (render views are one layer,
// textures.c vk_view, clamped as there).
static TexBackend *cca_target(uint32_t *layer) {
    NvnTexture *d = st.rt.depth;
    TexBackend *b = d ? d->backend : NULL;
    if (!b || !b->image || b->aspect != VK_IMAGE_ASPECT_DEPTH_BIT || b->layers < 2 || b->layers > 32 || b->levels != 1 ||
        b->samples != 1 || b->base_type != VK_IMAGE_VIEW_TYPE_2D_ARRAY)
        return NULL;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i]) return NULL;
    uint32_t ly = st.rt.has_dview && (st.rt.dview.setmask & 2) ? st.rt.dview.min_layer : 0;
    *layer = ly < b->layers ? ly : b->layers - 1;
    return b;
}
// The whole image cleared to dval, outside any pass. Before it: begin_pass's pass barrier (an execution dependency on
// everything earlier, the earlier passes' attachment writes made available), or clear()'s own barrier when a pass of
// the chain was ended for it. After it: its writes made visible to everything after (the passes' depth tests, the
// shadow copy and lighting that sample the cascades).
static void cca_whole(VkCommandBuffer cb, TexBackend *b, float dval, uint32_t ly) {
    if (g_gpuprof_frame || prof_enabled())
        gp_mark(cb, "clear all layers (cascade_clear_all): depth %ux%u, %u layers, value %g", b->width, b->height, b->layers, (double)dval);
    VkClearDepthStencilValue v = {dval, 0};
    VkImageSubresourceRange r = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, b->layers};
    rec_CmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .image = b->image, .subresourceRange = r};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    rec_CmdPipelineBarrier2(cb, &di);
    vk_tex_wrote(b);
    if (g_gpuprof_frame || prof_enabled()) gp_mark(cb, "after clear all layers: depth %ux%u layer %u", b->width, b->height, ly);
}
// A clear of the whole of layer ly of the chain's image (dval its value): CCA_SKIP, it holds that value already (the
// whole clear, nothing drawn into it since); CCA_WHOLE, the caller clears the image whole now (cca_whole) and this
// layer with it; CCA_NORMAL, it is cleared as before.
static int cca_layer_clear(uint32_t ly, float dval) {
    uint32_t bit = 1u << ly;
    bool first = !cca.seen;
    if (cca.seen & bit) cca.mixed = true;
    if (first) cca.dval = dval;
    else if (dval != cca.dval) cca.mixed = true;
    cca.seen |= bit;
    if (cca.spec & bit) {
        bool same = (cca.pending & bit) && dval == cca.wdval;
        cca.spec &= ~bit;
        cca.pending &= ~bit;
        if (same) { stat_cca_skip++; return CCA_SKIP; }
        stat_cca_fallback++;  // (drawn into since, or another value: cleared again)
        return CCA_NORMAL;
    }
    // (the first clear of the chain, and no other layer drawn into in it yet: the whole clear takes nothing drawn)
    if (!first || cca.whole || (dval != 0.0f && dval != 1.0f) || (cca.touched & cca.all & ~bit)) return CCA_NORMAL;
    const CcaHist *h = cca_hist(cca.b, cca.serial, false);
    if (!h || h->streak < 2 || h->good_frame + 1 != cca.frame || cca.frame < h->hold_until) return CCA_NORMAL;
    static int nlog;
    if (nlog++ < 8)
        LOG("[vk] cascade_clear_all: frame %llu, a %ux%u depth image of %u layers cleared whole at layer %u's clear (value %g; "
            "every layer cleared in one chain in the last %u frames)\n", (unsigned long long)cca.frame, cca.w, cca.h, cca.layers,
            ly, (double)dval, h->streak);
    cca.whole = true;
    cca.wdval = dval;
    cca.spec = cca.pending = cca.all & ~bit;
    stat_cca_all++;
    return CCA_WHOLE;
}
// (begin_pass) a pass into layer ly of b, a candidate (cca_target), with its render area the whole layer: it continues
// the chain or begins one; begun with a load-op clear (fold_d), that clear is decided here
static void cca_pass(VkCommandBuffer cb, TexBackend *b, uint32_t ly, VkRenderingAttachmentInfo *da, bool fold_d) {
    if (cca.chain && (cca.b != b || cca.image != b->image || cca.serial != b->serial)) cca_end("a pass into another image");
    if (!cca.chain) {
        cca.chain = true;
        cca.b = b, cca.image = b->image, cca.serial = b->serial, cca.frame = renderer_present_count();
        cca.w = b->width, cca.h = b->height, cca.layers = b->layers;
        cca.all = b->layers >= 32 ? ~0u : (1u << b->layers) - 1;
        cca.seen = cca.spec = cca.pending = cca.touched = 0;
        cca.mixed = cca.dirty = cca.whole = false;
        NvnTexture *d = st.rt.depth;
        cca.addr = d->addr;
        cca.end = d->addr ? d->addr + tegra_total_size(&d->layout) : 0;
    }
    cca.layer = (int)ly;
    if (!fold_d) return;  // (begun with LOAD: a clear may come in the pass, clear())
    int r = cca_layer_clear(ly, da->clearValue.depthStencil.depth);
    if (r == CCA_WHOLE) cca_whole(cb, b, da->clearValue.depthStencil.depth, ly);
    if (r != CCA_NORMAL) da->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;  // (it holds the value now; clear_fold.d stays: no clear in clear())
}

static void env_cube_drawn(void);
static void begin_pass(void) {
    barr.after_dispatch = false;  // (dispatch_compute: a pass in between)
    if (ps.open && !st.rt_dirty) return;
    uint64_t new_key = det_on() ? det_key() : 0;  // (the hash of st.rt: only where targets are left out, Mali)
    uint8_t new_detached = det_predict(new_key);
    fbk.det_no_next = false;
    cca.benign_end = true;  // (opt cascade_clear_all: a pass follows; it decides about the chain itself)
    vk_end_pass();  // (notes what the pass that ends wrote under its own key)
    cca.benign_end = false;
    env_cube_drawn();  // (a face of a cube drawn again: env_cube_thin)
    depth_twin_before_pass(st.rt.ncolor > 0 ? st.rt.color[0] : NULL);
    if (st.rt.ncolor > 0 && st.rt.color[0] && st.rt.color[0]->backend && ((TexBackend *)st.rt.color[0]->backend)->presented)
        last_display_drawn = st.rt.color[0];
    ps.key = new_key;
    ps.detached = new_detached;
    ps.serial++;
    if (det_on()) {
        static uint64_t passes, slots, t0;
        passes++;
        slots += (uint64_t)__builtin_popcount(new_detached);
        uint64_t now = SDL_GetTicksNS();
        if (!t0) t0 = now;
        if (now - t0 > 4000000000ull) {
            LOG("[vk] passes %llu, color targets left out %llu, wrong guesses %llu; fragment-only barriers %llu, restarts %llu (4 s)\n",
                (unsigned long long)passes, (unsigned long long)slots, (unsigned long long)stat_det_miss,
                (unsigned long long)stat_frag_barriers, (unsigned long long)stat_frag_restarts);
            passes = slots = stat_det_miss = stat_frag_barriers = stat_frag_restarts = 0;
            t0 = now;
        }
    }
    ps.ds_written = false;
    ps.color_written = ps.color_unsynced = pass_color_unsynced_other = ps.feedback = 0;
    fb_or_state = 0;
    fbk.det_written = 0;
    if (dl_on == 2) renderer_flush();  // (SAVAGEWIND_VK_DEVLOST_TRACE=2: each pass its own submission)
    // BOTW records a whole frame into one command list. Submitted only at its end, the GPU sat idle while the list was
    // translated (~13 ms in the open world) and only then rendered it, and the game waits for the GPU to finish a frame
    // (nvnSyncWait) before it goes on: the two times added up, a fifth of the frames ran over 31.7 ms, and the game
    // went to 20 fps. A submission at a pass boundary every ~300 draws lets the GPU work on the frame meanwhile.
    // SAVAGEWIND_VK_SUBMIT_DRAWS=<n> sets the count (0: one submission per command list, as before).
    // Bigger pieces on a machine of 4 cores or fewer with the GPU overlap (opt submit_big): about 1200 draws, not 300.
    // Each submission costs the recorder thread ~0.1 ms in the driver (RADV) and the render thread a fresh command
    // buffer (dynamic state set again, vertex data copied again), and there every cycle is frame rate. Not the whole
    // list in one piece: the GPU then starts a frame only once it is translated, and walking at the castle and in
    // Kakariko had 40-100 frames over 22 ms in 23 s where 300 and 1200 had 0-5 (the game's wait on the GPU).
    // Steam Deck, native, alternating starts: submissions 9.5 -> 5 a frame at the castle (8.5 -> 4 in Kakariko),
    // the recorder 6.7 -> 6.2 ms a frame (5.2 -> 4.8), the render thread 13.0 -> 12.9 (10.3 -> 10.0).
    static int submit_draws = -1, submit_big;
    if (submit_draws < 0) {
        const char *e = getenv("SAVAGEWIND_VK_SUBMIT_DRAWS");
        int cores = plat_core_count();
        submit_big = !e && gpu_overlap() && (cores > 0 ? cores : plat_cpu_count()) <= 4;
        submit_draws = e ? atoi(e) : 300;
        if (submit_big) LOG("[vk] command lists go to the GPU in pieces of about 1200 draws (4 cores or fewer, GPU overlap; opt submit_big 0: 300)\n");
    }
    uint32_t piece = submit_big && OPT_ON(SUBMIT_BIG) ? 1200 : (uint32_t)submit_draws;
    // Not once the list has recorded a shader that stores to guest memory (global memory, the imported heap): run
    // on the GPU while the rest of the list is translated, it wrote memory this thread was copying for later draws and
    // dispatches (uniforms, vertices), they got half-written data, and the GPU faulted on a write (~1 world load in
    // 7). The rest of such a list goes in one piece at its end and sees the memory as it was, as before. (Waiting for
    // the piece instead cost more: the GPU is ~13 ms behind the translation at that point of BOTW's frame.)
    static int no_hold = -1;  // (debugging) SAVAGEWIND_VK_NO_HOLD=1: pieces go on after such a shader too
    if (no_hold < 0) no_hold = getenv("SAVAGEWIND_VK_NO_HOLD") != NULL;
    if (piece > 0 && barr.chunk_draws >= piece && (!barr.chunk_hold || no_hold))
        vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    st.rt_dirty = false;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++)  // (before the pass's command buffer is taken: a flush ends it)
        if (st.rt.color[i] && (st.rt.color[i]->flags & 0x40) && linear_target_behind(st.rt.color[i])) {
            renderer_flush();  // (its wait applies the copies back)
            break;
        }
    VkCommandBuffer cb = vk_cmd();
    // SAVAGEWIND_VK_BARRIER_FRAG=1 (test, Mali-G610 performance): the barrier at a pass's start waits for everything
    // before it, but holds back only the new pass's fragment work, not its vertex / tiling work, so a tiler overlaps the
    // two passes. Wrong where the pass's vertex stage reads what the previous work wrote (a measurement, not a fix).
    static int bfrag = -1;
    if (bfrag < 0) {  // (on by default on Mali; =0: off)
        const char *e = getenv("SAVAGEWIND_VK_BARRIER_FRAG");
        bfrag = e ? atoi(e) != 0 : g_vk.is_mali;
        LOG("[vk] pass barriers hold back only fragment work where they can: %s\n", bfrag ? "on" : "off");
    }
    bool frag_only = bfrag && !barr.vtx_hazard && !ps.vs_reads_next;
    ps.frag_only = frag_only;
    ps.vs_reads_next = false;
    if (frag_only) {
        stat_frag_barriers++;
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                               VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        rec_CmdPipelineBarrier2(cb, &di);
    } else {
        pass_barrier(cb);  // passes, copies and dispatches see each other's results
        barr.vtx_hazard = false;
    }
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
        ck_mark(cb, "pass", (uint32_t)st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                st.rt.depth ? st.rt.depth->width << 16 | (st.rt.depth->height & 0xffff) : 0,
                st.program ? st.program->stages[1].code_addr : 0);
    }
    if (fbt_on()) {
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        LOG("[fbtrace] pass %d color %ux%u fmt %#x, feedback targets %#x\n", st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
            t0 ? t0->format : 0, ps.feedback);
    }
    if (g_gpuprof_frame || prof_enabled()) {
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        NvnTexture *d = st.rt.depth;
        const TexBackend *db = d ? d->backend : NULL;  // (the depth image as made: its Vulkan format and host size)
        gp_mark(cb, "pass: %d color %ux%u fmt %#x, depth %ux%u (vk %d %ux%u)", st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
                t0 ? t0->format : 0, d ? d->width : 0, d ? d->height : 0, db ? (int)db->format : 0, db ? db->width : 0,
                db ? db->height : 0);
    }
    vk_tex_rt_scope = true;  // (opt r8_dcc: images made from here to the depth target's view are made to be drawn into)
    {   // one scale for the pass: attachments the size of a scaled one are scaled too (BOTW's G-buffer mixes
        // targets the scaling heuristic takes and ones it does not; the unscaled ones got only part of the pass)
        NvnTexture *all[9];
        int n = 0;
        for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) all[n++] = st.rt.color[i];
        if (st.rt.depth) all[n++] = st.rt.depth;
        for (int i = 0; i < n; i++) {
            if (!renderer_texture_scalable(all[i])) continue;
            for (int k = 0; k < n; k++)
                if (all[k]->width == all[i]->width && all[k]->height == all[i]->height) vk_make_scalable_like(all[k], all[i]);
            break;
        }
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
#ifdef VK_KHR_unified_image_layouts  // (Vulkan headers 1.4.321+; older ones never enable feedback loops: device.c)
    VkAttachmentFeedbackLoopInfoEXT ca_fb[8];
#endif
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    ps.out = false;
    ps.ncolor = (uint32_t)st.rt.ncolor;
    ps.dbg_n = st.rt.ncolor > 8 ? 8 : st.rt.ncolor;
    for (int i = 0; i < ps.dbg_n; i++) ps.dbg[i] = st.rt.color[i];
    {   // (debugging) SAVAGEWIND_LOG_RENDER_TEX=<w>x<h>: passes that draw into textures of that size
        static int lw = -1, lh;
        if (lw < 0) { lw = 0; if (getenv("SAVAGEWIND_LOG_RENDER_TEX")) sscanf(getenv("SAVAGEWIND_LOG_RENDER_TEX"), "%dx%d", &lw, &lh); }
        static int n;
        for (int i = 0; lw && i < ps.dbg_n && n < 5000; i++)
            if (st.rt.color[i] && (int)st.rt.color[i]->width == lw && (int)st.rt.color[i]->height == lh)
                LOG("[rt] frame %llu: #%llu %ux%ux%u f%#x target %u drawn at level %u layer %u (view set %#x)\n",
                    (unsigned long long)renderer_present_count(), (unsigned long long)st.rt.color[i]->debug_id, lw, lh,
                    st.rt.color[i]->depth, st.rt.color[i]->format, st.rt.color[i]->target, st.rt.cview[i].base_level,
                    st.rt.cview[i].min_layer, st.rt.has_cview[i] ? st.rt.cview[i].setmask : 0), n++;
    }
    ps.fs = g_cur_fs_hash;
    ps.nlinear = 0;
    for (int i = 0; i < ps.dbg_n; i++)
        if (st.rt.color[i] && (st.rt.color[i]->flags & 0x40)) {  // NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET
            ps.linear[ps.nlinear] = st.rt.color[i];
            ps.linear_view[ps.nlinear] = st.rt.cview[i];
            ps.linear_has_view[ps.nlinear++] = st.rt.has_cview[i];
            linear_target_sync(st.rt.color[i]);
        }
    ps.dbg_draws = 0;
    ps.samples = 1;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ps.color[i] = VK_FORMAT_UNDEFINED;
        if (!t) continue;
        renderer_mark_gpu_owned(t);
        VkImageView v = vk_view(t, &st.rt.cview[i], st.rt.has_cview[i], true, TEXTYPE_2D);
        TexBackend *b = t->backend;
        if (v) pass_barrier_note(b);  // (the image the view is of: vk_view may have made or changed it)
        if (v) vk_tex_wrote(b);  // (the pass's draws may write it)
        if (b && b->drawn_frame != renderer_present_count()) { b->prev_drawn = b->drawn_frame; b->drawn_frame = renderer_present_count(); }
        bool blocks = b && b->block_pending;  // (a view of a compressed image's blocks: drawn into b->block)
        if (blocks) {
            b->block_pending = false;
            if (v && ps.nblock < 8) ps.block[ps.nblock++] = b;
        }
        if (!v) continue;
        if (ps.detached & (1u << i)) continue;  // (left out: this pass doesn't draw into it, det_tab)
        // #385: RenderDoc also shows duplicate G-buffer attachments on RADV Phoenix.
        // Opt-in test of the existing Mali correction, without enabling unrelated Mali paths.
        static int dedup = -1;
        if (dedup < 0) dedup = (getenv("SAVAGEWIND_VK_DEDUP_ATTACHMENTS") &&
                              atoi(getenv("SAVAGEWIND_VK_DEDUP_ATTACHMENTS")) != 0) | g_vk.turnip;
        // (MoltenVK too: Apple's GPUs are tilers like Mali. Each attachment has its own tile memory and both store at
        // the end of every 32x32 tile in no set order, so the G-buffer took the unwritten duplicate's contents in random
        // tiles - square blocks of wrong lighting over the scene.)
        // (Turnip as well, in dedup so that this function keeps its profile; Adreno's tiles: old G-buffer contents over the new, Link black and a ghost of the scene in some
        // shrines - #875, found and tried on an Adreno 830 by DoomCanoe)
        if (g_vk.is_mali || g_vk.moltenvk || dedup) {  // BOTW binds targets 1 / 3 again as 2 / 4, never writing the duplicates.
            // Twice is undefined in Vulkan; an unwritten slot can store loaded contents over the drawn one.
            // Keep only the first view. Its pipeline format is retained; the duplicate stays UNDEFINED.
            int dup = -1;
            for (int j = 0; j < i && dup < 0; j++) if (ca[j].imageView == v) dup = j;
            if (dup >= 0) {
                static int nlog;
                if (nlog++ < 4) LOG("[vk] render target slot %d is slot %d again: attached once (dedup %d)\n", i, dup, dedup);
                continue;
            }
        }
        ca[i].imageView = v;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (b->feedback_seen && b->feedback_ok) {  // a target some draw samples while writing it (resolve_feedback)
            if (g_vk.feedback_layout) {
                if (!b->in_feedback_layout && ps.nfbl < 8) {
                    feedback_layout_move(cb, b, true);
                    ps.fbl[ps.nfbl++] = b;
                }
                ca[i].imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
            } else {
#ifdef VK_KHR_unified_image_layouts
                ca_fb[i] = (VkAttachmentFeedbackLoopInfoEXT){.sType = VK_STRUCTURE_TYPE_ATTACHMENT_FEEDBACK_LOOP_INFO_EXT,
                                                             .feedbackLoopEnable = VK_TRUE};
                ca[i].pNext = &ca_fb[i];
#endif
            }
            ps.feedback |= (uint8_t)(1u << i);
        }
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        if (renderer_texture_first_write(t) || fresh) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        ps.color[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && vk_format(t->format) == b->format
                      ? vk_format(st.rt.cview[i].format) : b->format;
        ps.color[i] = vk_view_format(b, ps.color[i]);  // (g_vk.lean_usage: the format its view really has)
        // Drawn into through a view of a compressed image's blocks: the pipeline's format is the block image's, the one
        // attached. (The same as above for a real BC image. For Mali's R8 images (SAVAGEWIND_VK_BC4_CPU) the line above
        // gives R8_UNORM, so the NPC speech bubbles' encode draws ran pipelines made for one UNORM channel into the
        // RGBA16 UINT block image: undefined in Vulkan (VUID-vkCmdDraw-colorAttachmentCount-06180), and the G / B / A
        // channels are the blocks' 48 index bits - what shapes the bubble's edges and rounded ends.)
        if (blocks && b->block) ps.color[i] = b->block->format;
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        if (blocks) ew = b->block->width, eh = b->block->height;
        if (!w) { renderer_texture_scale(t, &ps.sx, &ps.sy); ps.out = b->rs_group == RS_OUT; w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        ps.samples = b->samples;
    }
    ps.depth = ps.stencil = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    if (st.rt.depth) {
        renderer_mark_gpu_owned(st.rt.depth);
        VkImageView v = vk_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, TEXTYPE_2D);
        TexBackend *b = st.rt.depth->backend;
        if (v) pass_barrier_note(b);
        if (v) vk_tex_wrote(b);
        if (b && b->drawn_frame != renderer_present_count()) { b->prev_drawn = b->drawn_frame; b->drawn_frame = renderer_present_count(); }
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; ps.depth = b->format; }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; ps.stencil = b->format; }
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &ps.sx, &ps.sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!ps.ncolor) ps.samples = b->samples;
        }
    }
    vk_tex_rt_scope = false;
    if (st.rt.depth) {
        for (int i = 0; i < st.rt.ncolor; i++) {
            if (st.rt.color[i] && vk_texture_scale_group(st.rt.color[i]) == RS_SCENE) {
                scene_depth = st.rt.depth;
                TexBackend *sdb = vk_tex(st.rt.depth, false);
                if (sdb && sdb->image) {
                    int k = 0;  // (its size's entry, else the oldest)
                    for (int j = 0; j < 4; j++)
                        if (scene_depths[j].w == sdb->width && scene_depths[j].h == sdb->height) { k = j; break; }
                        else if (scene_depths[j].frame < scene_depths[k].frame) k = j;
                    scene_depths[k].t = st.rt.depth, scene_depths[k].w = sdb->width, scene_depths[k].h = sdb->height;
                    scene_depths[k].frame = renderer_present_count();
                }
                break;
            }
        }
    }
    if (!w) { ps.sx = ps.sy = 1; minw = minh = 16; }
    ps.w = minw; ps.h = minh;
    {   // (debugging) SAVAGEWIND_LOG_NULL_VIEWS=1: each new shape of pass with a target slot that has no view
        static int on = -1, nseen;
        static uint32_t seen[64];
        if (on < 0) on = getenv("SAVAGEWIND_LOG_NULL_VIEWS") != NULL;
        uint32_t unbound = 0, noview = 0, vol = 0, lin = 0;
        for (uint32_t i = 0; on && i < ps.ncolor && i < 8; i++) {
            if (!st.rt.color[i]) unbound |= 1u << i;
            else if (!ca[i].imageView) noview |= 1u << i;
            else {
                TexBackend *b = st.rt.color[i]->backend;
                if (b && b->base_type == VK_IMAGE_VIEW_TYPE_3D) vol |= 1u << i;
                if (st.rt.color[i]->flags & 0x40) lin |= 1u << i;
            }
        }
        bool d_lost = on && st.rt.depth && !has_d && !has_s;
        uint32_t key = ps.ncolor | unbound << 4 | noview << 12 | (uint32_t)d_lost << 20 | (uint32_t)has_d << 21 |
                       (uint32_t)(vol != 0) << 22 | (uint32_t)(lin != 0) << 23 | (uint32_t)(ps.nblock != 0) << 24;
        static int nvoid;
        bool known = !on || (!unbound && !noview && !d_lost && w && !vol && !lin && !ps.nblock);
        for (int k = 0; !known && k < nseen; k++) known = seen[k] == key;
        if (on && !w && nvoid < 40) known = false, nvoid++;
        if (!known && nseen < 64) {
            seen[nseen++] = key;
            LOG("[rt] frame %llu: pass of %u color (unbound %#x, no view %#x, 3D slice %#x, linear %#x, blocks %u), depth %s%s\n",
                (unsigned long long)renderer_present_count(), ps.ncolor, unbound, noview, vol, lin, ps.nblock,
                d_lost ? "without a view" : has_d ? "yes" : "no", w ? "" : ": nothing to draw into");
            for (uint32_t i = 0; i < ps.ncolor && i < 8; i++)
                if (noview >> i & 1)
                    LOG("[rt]   slot %u: %ux%ux%u format %#x target %u\n", i, st.rt.color[i]->width, st.rt.color[i]->height,
                        st.rt.color[i]->depth, st.rt.color[i]->format, st.rt.color[i]->target);
        }
    }
    // A pass with nothing to draw into: every color target without a view and no depth (BOTW draws into a 32x32x32
    // BC4 volume, whose blocks this backend can't render to). Its draws land nowhere, so it is not begun and they are
    // skipped: Intel's Windows driver (UHD 620, API 1.3.215) crashed in vkCmdBeginRendering on such a pass, a null
    // dereference in the first seconds of the game (#132). SAVAGEWIND_VK_EMPTY_PASS=1: begun anyway, as before.
    static int empty_pass = -1;
    if (empty_pass < 0) empty_pass = getenv("SAVAGEWIND_VK_EMPTY_PASS") != NULL;
    ps.void_ = !w && !empty_pass;
    if (ps.void_) {
        if (cca.chain) cca_end("a pass with nothing to draw into");
        ps.open = true;
        key_gen++;
        stat_passes++;
        return;
    }
    // (opt cascade_clear_all) a pass that can be one of a chain: one layer of a layered depth image, the render area all
    // of it. The fold below takes the clear's scissor at this pass's scale, as clear() does once the pass has begun (it
    // has the previous pass's otherwise: most likely why the first cascade, after a pass of another scale, came out in
    // the c6 gpuprof as LOAD and a vkCmdClearAttachments of the whole layer, while the next two folded).
    TexBackend *cca_b = NULL;
    uint32_t cca_ly = 0;
    if (__builtin_expect(cca.opt | OPT_VAL(CASCADE_CLEAR_ALL), 0) && cca_sync()) {
        cca_b = has_d && !has_s ? cca_target(&cca_ly) : NULL;
        if (cca_b && (minw != cca_b->width || minh != cca_b->height)) cca_b = NULL;
        if (cca_b && clear_fold.want) { drw.vp_sx = ps.sx; drw.vp_sy = ps.sy; drw.vp_ox = 0; drw.vp_oy = 0; }
    }
    pass_clear_fold_apply(&clear_fold,
                          clear_fold.want ? scissor_rect() : (VkRect2D){0},
                          minw, minh,
                          ca, ps.ncolor,
                          has_d ? &da : NULL,
                          has_s ? &sa : NULL);
    ps.mvec = -1;
    if (mvec_enabled() && has_d && ps.ncolor < 8 && ps.samples == 1) {  // (mvec.c) the motion target, appended
        TexBackend *mt = mvec_pass_target(st.rt.depth, minw, minh);
        if (mt) {
            pass_barrier_note(mt);  // (the motion target is drawn into too)
            uint64_t frame = renderer_present_count();
            ca[ps.ncolor] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                                          .imageView = post_view(mt), .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                          .loadOp = mvec_cleared == frame ? VK_ATTACHMENT_LOAD_OP_LOAD
                                                                                          : VK_ATTACHMENT_LOAD_OP_CLEAR,
                                                          .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            mvec_cleared = frame;
            mvec_depth = st.rt.depth;
            ps.color[ps.ncolor] = mt->format;
            ps.mvec = (int)ps.ncolor++;
        }
    }
    if (cca_b && ps.mvec < 0) cca_pass(cb, cca_b, cca_ly, &da, clear_fold.d);  // (pass_clear_fold_apply: whether the depth clear became the load op)
    else if (cca.chain) cca_end("another pass");
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}}, .layerCount = 1,
                          .colorAttachmentCount = ps.ncolor, .pColorAttachments = ca,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    if (g_vk.dummy_depth && dummy_depth_pass(&ri)) vk_dummy_depth(cb, &ri, &da, ps.samples);  // (here: the targets' samples)
    rec_CmdBeginRendering(cb, &ri);
    ps.open = true;
    key_gen++;  // (the pass's formats are in the pipeline key)
    prog_key_gen++;
    drw.vp_sx = ps.sx; drw.vp_sy = ps.sy; drw.vp_ox = 0; drw.vp_oy = 0;
    stat_passes++;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * ps.sx);
    *h = (int)lroundf(*h * ps.sy);
}

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) return (VkRect2D){{0, 0}, {ps.w, ps.h}};
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    // The views widened to a wider window (output_scale.c rt_persp): the HUD's layers are 16:9 views too, so their
    // content keeps its shape in the middle of the image, narrower than it. A scissor that doesn't span the final
    // image (the minimap's mask, menus' lists) moves with them; on a taller window, vertically.
    extern float output_view_shape(void);
    float shape = output_view_shape();
    int moved_x = 0, moved_y = 0;  // (by HUD at edges)
    if (shape > 1 && ps.out && ps.sx > 0 && sw < 16384) {
        FsInventoryClipLayout list;
        if (framepace_menu_ui() && st.rt.color[0] && fs_inventory_clip_layout(&list)) {
            double sx = (double)st.rt.color[0]->width / list.root_w;
            double sy = (double)st.rt.color[0]->height / list.root_h;
            int cx = (int)lround(list.clip_x * sx), cy = (int)lround(list.clip_y * sy);
            int cw = (int)lround(list.clip_w * sx), ch = (int)lround(list.clip_h * sy);
            if (abs(x - cx) <= 1 && abs(y - cy) <= 1 && abs(sw - cw) <= 1 && abs(sh - ch) <= 1) {
                // N_Cut_00 and item centers are in layout space; NVN's scissor is in guest target pixels.
                // Clip at the previous page's last item center; the next-page hint keeps its original right edge.
                int item = (int)lround(list.previous_item_x * sx), right = x + sw;
                if (item > x && item < right) {
                    x = item;
                    sw = right - x;
                }
            }
        }
        double gw = w / ps.sx;  // (the target's own width)
        if (x > 0 || x + sw < gw - 0.5) {
            double c = gw / 2, x0 = c + (x - c) / shape, x1 = c + (x + sw - c) / shape;
            x = (int)floor(x0); sw = (int)ceil(x1) - x;
            int edge_mode = hud_edges_now(shape);
            if (edge_mode) {
                double sdx = hud_edge_scissor_dx((x0 + x1) / 2.0, gw, shape);
                double gh = ps.sy > 0 ? h / ps.sy : h;
                float edge_x = 1.0f / (float)shape;
                float mx = (float)((x0 + x1) / gw - 1.0);
                float my = (float)(1.0 - (y * 2.0 + sh) / gh);
                if (!hud_context_native(shape, mx, my, edge_x, 1) && sdx != 0 && hud_kind() != UI_LAYOUT_CONTEXT &&
                    hud_edge_moves(edge_mode, my, 1.0f) &&
                    !(hud_quick && hud_quick_bar(mx, my, edge_x, 1.0f)))
                    x += moved_x = (int)round(sdx);
            }
        }
    }
    if (shape < 1 && ps.out && ps.sy > 0 && sh < 16384) {  // (a taller window: the same, vertically)
        double gh = h / ps.sy;
        if (y > 0 || y + sh < gh - 0.5) {
            double c = gh / 2, y0 = c + (y - c) * shape, y1 = c + (y + sh - c) * shape;
            y = (int)floor(y0); sh = (int)ceil(y1) - y;
            if (output_pause_extra_y() > 0)
                y -= (int)round(hud_pause_edge_dy((float)(1 - (y0 + y1) / gh), shape) * gh / 2);
            y -= (int)round(hud_layout_dy(shape) * gh / 2);
            int edge_mode = hud_edges_now(shape);
            if (edge_mode) {
                double sdy = hud_edge_scissor_dy((y0 + y1) / 2.0, gh, shape);
                double gw = ps.sx > 0 ? w / ps.sx : w;  // (a quick menu's bar, an event: as for the panes)
                if (!hud_context_native(shape, (float)((x + sw / 2.0) / gw * 2 - 1),
                                       (float)(1 - (y0 + y1) / gh), 1, shape) && sdy != 0 && hud_edge_moves(edge_mode, (float)(1 - (y0 + y1) / gh), (float)shape) &&
                    !(hud_quick && hud_quick_bar_px(x + sw / 2.0, (y0 + y1) / 2.0, gw, gh, shape)))
                    y += moved_y = (int)round(sdy);
            }
        }
    }
    float hud_s = ps.out && sw < 16384 && sh < 16384 && ps.sx > 0 && ps.sy > 0 ? hud_scale_now() : 1;
    if (hud_s != 1) {  // (the minimap's mask goes with the minimap: a scissor over about the whole image is left alone)
        double gw = w / ps.sx, gh = h / ps.sy;
        float mx = (float)((x - moved_x + sw / 2.0) / gw * 2 - 1), my = (float)((y - moved_y + sh / 2.0) / gh * 2 - 1);
        if (!hud_context_native(shape, mx, -my, 1 / fmaxf(shape, 1), fminf(shape, 1)) &&
            sw < gw * 0.9 && sh < gh * 0.9 && !(hud_quick && fabsf(mx) < 0.72f && fabsf(my) < 0.6f)) {
            double px = x, py = y, pw = sw, ph = sh;
            if (talk_scale_now() != 1) {
                double ax = gw / 2, ay = gh / 2 + gh / 2 * fmin(shape, 1);
                px = ax + (px - ax) * hud_s; pw *= hud_s;
                py = ay + (py - ay) * hud_s; ph *= hud_s;
            } else {
                hud_scale_span(&px, &pw, gw / 2, gw / 2 / fmax(shape, 1), hud_s, moved_x);
                hud_scale_span(&py, &ph, gh / 2, gh / 2 * fmin(shape, 1), hud_s, moved_y);
            }
            x = (int)floor(px), y = (int)floor(py);
            sw = (int)ceil(px + pw) - x, sh = (int)ceil(py + ph) - y;
        }
    }
    if (drw.vp_sx != 1 || drw.vp_sy != 1 || drw.vp_ox != 0 || drw.vp_oy != 0) {
        double x0 = floor(x * (double)drw.vp_sx + drw.vp_ox), y0 = floor(y * (double)drw.vp_sy + drw.vp_oy);
        double x1 = ceil(((double)x + sw) * drw.vp_sx + drw.vp_ox), y1 = ceil(((double)y + sh) * drw.vp_sy + drw.vp_oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
    }
    if (drw.hud_clip && ps.out) sw = sh = 0;  // (a pane wholly off a 16:9 screen: see hud_patch)
    if (drw.hud_cut && ps.out && shape > 1) {  // (a pause menu pane across a 16:9 screen's side: see hud_patch)
        double c = w / 2.0, half = w / 2.0 / shape;
        int bx0 = (int)floor(c - half), bx1 = (int)ceil(c + half);
        int x1 = x + sw;
        if (x < bx0) x = bx0;
        if (x1 > bx1) x1 = bx1;
        sw = x1 > x ? x1 - x : 0;
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)ps.w) w = (int)ps.w;
    if (h > (int)ps.h) h = (int)ps.h;
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}

static void apply_scissor(void) {
    // (passes outside the final image: the rectangle depends on nothing else than these, the same for most of a pass's
    // draws; scissor_rect was ~2 % of the render thread)
    static struct { const void *c, *d; uint32_t w, h; float s[6]; int32_t sc[4]; VkRect2D r; bool ok; } m;
    VkRect2D r;
    const float s6[6] = {ps.sx, ps.sy, drw.vp_sx, drw.vp_sy, drw.vp_ox, drw.vp_oy};
    if (!ps.out && m.ok && m.c == st.rt.color[0] && m.d == st.rt.depth && m.w == ps.w && m.h == ps.h &&
        !memcmp(m.s, s6, sizeof s6) && !memcmp(m.sc, st.scissor[0], sizeof m.sc)) {
        r = m.r;
    } else {
        r = scissor_rect();
        m.ok = !ps.out;
        m.c = st.rt.color[0], m.d = st.rt.depth, m.w = ps.w, m.h = ps.h, m.r = r;
        memcpy(m.s, s6, sizeof s6);
        memcpy(m.sc, st.scissor[0], sizeof m.sc);
    }
    dyn_check();
    if (!memcmp(&dc.sc, &r, sizeof r)) return;
    rec_CmdSetScissor(vk_cmd(), 0, 1, &r);
    dc.sc = r;
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport.
static void set_viewport(float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = {x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
    dyn_check();
    if (!memcmp(&dc.vp, &vp, sizeof vp)) return;
    rec_CmdSetViewport(vk_cmd(), 0, 1, &vp);
    dc.vp = vp;
}

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_LINE_WIDTH};
#define NDYN (sizeof DYN / sizeof DYN[0])

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    rec_CmdSetDepthBias(cb, 0, 0, 0);
    rec_CmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    rec_CmdSetBlendConstants(cb, bc);
    rec_CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    rec_CmdSetCullMode(cb, VK_CULL_MODE_NONE);
    rec_CmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    rec_CmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    rec_CmdSetDepthTestEnable(cb, VK_FALSE);
    rec_CmdSetDepthWriteEnable(cb, VK_FALSE);
    rec_CmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    rec_CmdSetStencilTestEnable(cb, VK_FALSE);
    rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    rec_CmdSetPrimitiveRestartEnable(cb, VK_FALSE);
    rec_CmdSetLineWidth(cb, 1.0f);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(ps.ncolor); MIX(ps.depth); MIX(ps.stencil); MIX(ps.samples);
    for (uint32_t i = 0; i < ps.ncolor; i++) MIX(ps.color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)ps.samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < ps.ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = ps.ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = ps.ncolor,
                                           .pColorAttachmentFormats = ps.color, .depthAttachmentFormat = ps.depth,
                                           .stencilAttachmentFormat = ps.stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout()};
    VkPipeline p = VK_NULL_HANDLE;
    if (vk_create_graphics_pipelines(g_vk.pcache, 1, &pi, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

// ---- cpuopts bit 512: the shadow cascades' draw budget
// BOTW draws the sun's shadow cascades (a depth 2D array of 3 layers, a pass of depth-only draws for each layer) in every
// frame: ~810 of the ~4,400 draws a frame in the open world, ~0.2 ms of GPU but a share of the render thread (a draw
// costs it about the same wherever it goes). With the bit set, the layers named by SAVAGEWIND_SHADOW_BUDGET_LAYERS (a
// mask of layer numbers, default 4: layer 2) are drawn only every SAVAGEWIND_SHADOW_BUDGET_PERIOD-th frame (default 2);
// in the frames between, the pass's draws and its clear are left out and the layer keeps the last frame's picture,
// which the frame's shadow lookups read with this frame's matrices. The cost: a far cascade lags the camera by a
// frame. Which layer is the farthest is not known without a run: the counts the control command reports (cpuopts: sb_*)
// show the draws a layer takes. A layer is left alone while the image it is in is not the one it was last seen in.
#define SB_LAYERS 8
static struct {
    uint64_t serial;              // the image the rest is about (TexBackend.serial)
    uint64_t last[SB_LAYERS];     // 1 + the last frame the layer was drawn (0: none)
    uint64_t decided[SB_LAYERS];  // 1 + the frame the layer's choice below was made in
    bool skip[SB_LAYERS];
} sb;
static _Atomic uint64_t sb_skip_draws, sb_skip_clears, sb_skip_passes, sb_drawn[SB_LAYERS], sb_cleared[SB_LAYERS];

// Is a layer left out of this frame: only when it is in the set and was drawn less than period frames ago.
// last: 1 + the frame it was last drawn in (0: never); set to this frame when it is drawn.
static bool shadow_budget_choose(uint64_t *last, uint64_t frame, bool in_set, uint32_t period) {
    if (in_set && *last && frame + 1 - *last < period) return true;
    *last = frame + 1;
    return false;
}

// Does the pass in progress draw a cascade layer that is left out of this frame? (a draw or a clear of its depth)
static bool shadow_budget_skip(bool is_draw) {
    NvnTexture *d = st.rt.depth;
    // (the shadow maps' rule, textures.c tex_scale_group: a square depth render target of 512 or more; a depth 2D array of 3)
    if (st.rt.ncolor || !d || d->target != 4 || d->depth != 3 || !(d->flags & 8) || d->width != d->height || d->width < 512 ||
        !renderer_format_is_depth(d->format))
        return false;
    TexBackend *b = d->backend;
    uint32_t layer = st.rt.has_dview && (st.rt.dview.setmask & 2) ? st.rt.dview.min_layer : 0;
    if (!b || layer >= SB_LAYERS) return false;
    static uint32_t layers = ~0u, period = 2;
    if (layers == ~0u) {
        const char *e = getenv("SAVAGEWIND_SHADOW_BUDGET_LAYERS");
        layers = e ? (uint32_t)strtoul(e, NULL, 0) & 0xff : 4;
        e = getenv("SAVAGEWIND_SHADOW_BUDGET_PERIOD");
        period = e ? (uint32_t)strtoul(e, NULL, 0) : 2;
        if (period < 1) period = 1;
        if (period > 8) period = 8;
        LOG("[vk] shadow cascade budget: layers %#x every %u frames\n", layers, period);
    }
    uint64_t frame = renderer_present_count();
    if (sb.serial != b->serial) {
        memset(&sb, 0, sizeof sb);
        sb.serial = b->serial;
    }
    if (sb.decided[layer] != frame + 1) {
        sb.decided[layer] = frame + 1;
        sb.skip[layer] = shadow_budget_choose(&sb.last[layer], frame, (layers >> layer & 1) != 0, period);
        if (sb.skip[layer]) stat_bump(&sb_skip_passes);
    }
    if (!sb.skip[layer]) {
        stat_bump(is_draw ? &sb_drawn[layer] : &sb_cleared[layer]);
        return false;
    }
    // (begin_pass notes the frames a target was drawn in; draws into a target no pass drew in the previous frame wait for
    // their shaders instead of being skipped while they build, one_shot_target: a layer drawn every second frame is not one)
    if (b->drawn_frame != frame) { b->prev_drawn = b->drawn_frame; b->drawn_frame = frame; }
    stat_bump(is_draw ? &sb_skip_draws : &sb_skip_clears);
    return true;
}

static void snapshots_invalidate_clear(NvnTexture *t);
static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    // (Accessibility > Outlines: the stencil it added to the scene's depth is cleared with the depth)
    if (index < 0 && depth && st.rt.depth && st.rt.depth->backend && ((TexBackend *)st.rt.depth->backend)->add_stencil)
        stencil = true, sval = 0, smask = 0xFF;
    if (index < 0 && (stage_cpu_opts() & 512) && shadow_budget_skip(false)) return;  // (a cascade layer left out of this frame)
    // (a snapshot of a target taken before this clear is stale after it: Mali's G-buffer snapshots, reused within the
    // pass that follows, were - when the clear began that very pass - the water's sky reflection lost for a frame)
    if (g_vk.is_mali) {  // (other GPUs: as before)
        if (index >= 0 && index < st.rt.ncolor && st.rt.color[index]) snapshots_invalidate_clear(st.rt.color[index]);
        if ((depth || stencil) && st.rt.depth) snapshots_invalidate_clear(st.rt.depth);
    }
    if (vk_hdr_game_enabled() && index >= 0 && index < st.rt.ncolor && st.rt.color[index]) {
        TexBackend *cb_ = vk_tex(st.rt.color[index], true);  // (a cleared presented image has no float picture now)
        if (cb_ && cb_->presented && !cb_->hdr_upgraded)
            vk_hdr_record(cb_->image, VK_NULL_HANDLE, VK_FORMAT_UNDEFINED, 0, 0);
    }
    if (index >= 0 && index < 8) {  // (a color target left out of the open pass: the pass ends, the next has it)
        if (ps.open && !st.rt_dirty && (ps.detached & (1u << index))) {
            det_note(ps.key, (uint8_t)(1u << index));
            st.rt_dirty = true;
        }
        if (!ps.open || st.rt_dirty) fbk.det_no_next = true;
    }
    clear_fold.c = clear_fold.d = clear_fold.s = false;
    // (only a clear that begins a pass can fold: after a draw, the clear must keep its place among the commands)
    clear_fold.want = clear_fold_on() && (!ps.open || st.rt_dirty) && (index < 0 || (mask & 0xF) == 0xF) &&
                      (!stencil || (smask & 0xFF) == 0xFF) && index < 8;
    if (clear_fold.want) {
        clear_fold.idx = index; clear_fold.d = depth; clear_fold.s = stencil; clear_fold.dval = dval; clear_fold.sval = sval;
        if (index >= 0) memcpy(clear_fold.val, color, 16);
    }
    begin_pass();
    clear_fold.want = false;
    if (index >= 0 && index < 8) fbk.det_written |= (uint8_t)(1u << index);
    if (index >= 0 && index < st.rt.ncolor && st.rt.color[index]) vk_tex_wrote(st.rt.color[index]->backend);  // (in an open pass too)
    if ((depth || stencil) && st.rt.depth) vk_tex_wrote(st.rt.depth->backend);
    if (ps.void_) return;
    VkCommandBuffer cb = vk_cmd();
    drw.vp_sx = ps.sx; drw.vp_sy = ps.sy; drw.vp_ox = 0; drw.vp_oy = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)ps.ncolor || ps.color[index] == VK_FORMAT_UNDEFINED)) return;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    // (opt cascade_clear_all) a depth clear in an open pass of the chain (one not folded into its load op): of the whole
    // layer, decided as begin_pass decides a folded one; of part of it, the layer is written (its pending clear goes)
    if (__builtin_expect(cca.layer >= 0, 0) && depth && ps.depth && !clear_fold.d && cca_sync() && cca.layer >= 0) {
        uint32_t ly = (uint32_t)cca.layer;
        bool whole_layer = simple && !stencil && rect.offset.x == 0 && rect.offset.y == 0 && rect.extent.width == cca.w &&
                           rect.extent.height == cca.h;
        int r = whole_layer ? cca_layer_clear(ly, dval) : CCA_NORMAL;
        if (!whole_layer) cca.pending &= ~(1u << ly), cca.touched |= 1u << ly;
        if (r == CCA_WHOLE) {
            // Ended for the clear (what the pass drew into the layer before it is cleared too, as the game's clear does),
            // the image cleared whole, and the same pass begun again (LOAD) for the draws that follow
            TexBackend *b = st.rt.depth->backend;
            cca.benign_end = true;
            vk_end_pass();
            cca.benign_end = false;
            cb = vk_cmd();
            VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                                        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .image = b->image, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, b->layers}};
            VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
            rec_CmdPipelineBarrier2(cb, &di);  // (the pass's depth writes before the clear, and every earlier reader)
            cca_whole(cb, b, dval, ly);
            st.rt_dirty = true;
            begin_pass();
            if (ps.void_) return;
            cb = vk_cmd();
        }
        if (r != CCA_NORMAL) depth = false;  // (no vkCmdClearAttachments for it)
    }
    if (simple) {
        VkClearAttachment a[2];
        uint32_t n = 0;
        if (index >= 0) {
            ps.color_unsynced |= (uint8_t)(1u << index);
            pass_color_unsynced_other |= (uint8_t)(1u << index);
            if (clear_fold.c) {
                stat_clear_folds++;
            } else {
                a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
                memcpy(a[n].clearValue.color.float32, color, 16);
                n++;
            }
        }
        VkImageAspectFlags dsa = (depth && ps.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && ps.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (clear_fold.d) dsa &= ~(VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT, stat_clear_folds++;
        if (clear_fold.s) dsa &= ~(VkImageAspectFlags)VK_IMAGE_ASPECT_STENCIL_BIT, stat_clear_folds++;
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}};
        VkClearRect cr = {rect, 0, 1};
        if (n) rec_CmdClearAttachments(cb, n, a, 1, &cr);
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    if (index >= 0) ps.color_unsynced |= (uint8_t)(1u << index), pass_color_unsynced_other |= (uint8_t)(1u << index);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vk_dyn_forget();
    dyn_defaults(cb);
    if (depth) { rec_CmdSetDepthTestEnable(cb, VK_TRUE); rec_CmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        rec_CmdSetStencilTestEnable(cb, VK_TRUE);
        rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)ps.w), (float)(h ? h : (int)ps.h), 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    rec_CmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    rec_CmdDraw(cb, 3, 1, 0, 0);
}

// ================================================================== programs
typedef struct Prog {
    ShaderInfo *vi, *fi;
    struct Prog *hdr;           // (hdr.c) the HDR tonemap variant of this program, made once; draws use it after scene_post
    bool hdr_tried;             // (the variant was attempted: no retry every frame when it is not ours)
    uint64_t code[2], cmax[2];  // translation inputs (copied: translated on the translator thread)
    int8_t ui;                  // vertex shader of the game's layouts (freecam_hud_drop): 0 unknown, 1 yes, -1 no
    int8_t cover;               // fragment shader of the ground cover (ground_cover): 0 unknown, 1 yes, -1 no
    ShaderKey vkey, fkey;
    VkShaderModule vs, fs;
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
    VkDescriptorSetLayout set_layout[2];
    VkPipelineLayout layout;
    struct StageBuildRef { void *v, *f; } stages;  // (the ProgBuild's StageBuilds: graphics pipeline libraries)
    bool vs_uses_vid;
    uint8_t fs_gather;  // (drw.up_fix) the fragment stage's first gathered texture: 0 not looked yet, 1 none, 2 + its slot
    _Atomic int state;  // 0 building, 1 ready, 2 failed
    uint8_t lean;       // the lean forms it is translated with (benchopt xlate_lean when the program was first drawn)
    // Its motion vector variants once they are built (draw_, mvec.c), by the pass's motion target slot: [0] the motion
    // program, [1] the reactive mask's. (Looked up through get_program for every scene draw, their keys made anew
    // each time, they cost the translating thread ~0.2 ms a frame.)
    void *mv[2][8];
    struct Prog *cap;  // its ray tracing capture variant once built (draw_, raytrace.c)
    // The fragment material cache (stage_set_reuse, SAVAGEWIND_VK_STAGE_REUSE): whether set 1 can be kept, and the
    // uniform buffers it compares. (Last: in the middle they moved the fields every draw reads, ~2% of the render
    // thread at 720p with the cache off.)
    bool reuse_stage[2];
    uint32_t reuse_mask[2];
    uint8_t set_idx[2][MAX_BIND];
    uint8_t set_n[2];
    bool has_rscale[2], has_tint[2];
} Prog;

static void prog_index_sets(Prog *p) {
    p->set_n[0] = p->set_n[1] = 0;
    p->has_rscale[0] = p->has_rscale[1] = false;
    p->has_tint[0] = p->has_tint[1] = false;
    for (int i = 0; i < p->nbinds; i++) {
        const VkBindingInfo *b = &p->binds[i];
        if (b->set > 1) continue;
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding == 18) p->has_rscale[b->set] = true;
        else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding == 19) p->has_tint[b->set] = true;
        else p->set_idx[b->set][p->set_n[b->set]++] = (uint8_t)i;
    }
}

// CPU preparation switches. One mask, set by SAVAGEWIND_VK_CPU_OPTS (any base) or live by the cpuopts command
// (SAVAGEWIND_CONTROL + SAVAGEWIND_VK_CPU_BENCH=1). Its two low bits are the material cache mode (0 off, 1 the
// conservative reuse, 2 reuse across vertex programs), which SAVAGEWIND_VK_STAGE_REUSE=0..2 also sets (it wins over
// the low bits of the mask). The other bits:
// 16 throughput-bound descriptor-set hash, 32 texture change detection from the write watch (textures.c),
// 64 cache-line guest copy table and prefetches ahead of a draw's constant buffers and textures,
// 128 block bitmap in front of the storing-shader range search (gw_overlaps, gw_check) and a static scratch for the
// descriptor writes of a set (stage_set), so that neither the draw path's frame needs a stack probe,
// 512 far shadow cascades drawn every second frame (shadow_budget_skip). KNOWN BAD: the ground and rocks flicker while
// the camera pans (the stale cascade is read with this frame's matrices; seen and confirmed gone without it, 2026-11-18). Off.
// Two switches for the guest's threads, mirrored to plain variables (stage_cpu_publish) because they are read there:
// 1024 the dispatch of an indirect call from a per-thread table that also holds the host (HLE) targets, without the
// thread-local lookup and with the slow path out of line (runtime/dispatch.c dispatch_fast),
// 2048 a command buffer leaves the registry with two pointer writes instead of a walk of the list (nvn/cmdbuf.c).
#define CPU_OPTS_REUSE 3
#define CPU_OPTS_VALID (CPU_OPTS_REUSE | 3824)  // (3824 = 16 + 32 + 64 + 128 + 512 + 1024 + 2048)
#define CPU_OPTS_USAGE "cpuopts [mask]"
// The default with no SAVAGEWIND_VK_CPU_OPTS: every bit but 512, the material cache off (Beta 1, 5600X + RTX 3060,
// 1080p, the same build either way: Plateau +6.0%, Castle +4.7%, Hateno +2.1%, Rito +1.9% over 0). =0 runs the code as
// it was before the mask.
#define CPU_OPTS_DEFAULT 3312
static _Atomic int stage_cpu_options = -1;
static _Atomic uint64_t stage_reuse_calls, stage_reuse_eligible, stage_reuse_hits;
// The bits the guest's threads read (runtime/dispatch.c, nvn/cmdbuf.c), as plain variables there.
static void stage_cpu_publish(int mask) {
    g_opt_dispatch_fast = (mask & 1024) != 0;
    g_opt_cb_unlink = (mask & 2048) != 0;
}

static __attribute__((noinline)) int stage_cpu_opts_init(void) {
    const char *e = getenv("SAVAGEWIND_VK_CPU_OPTS");
    int opts = e ? (int)(strtoul(e, NULL, 0) & CPU_OPTS_VALID) : CPU_OPTS_DEFAULT;
    const char *r = getenv("SAVAGEWIND_VK_STAGE_REUSE");
    if (r) {
        int m = atoi(r);
        opts = (opts & ~CPU_OPTS_REUSE) | (m < 0 || m > 2 ? 0 : m);
    }
    if ((opts & CPU_OPTS_REUSE) == CPU_OPTS_REUSE) opts &= ~CPU_OPTS_REUSE;
    int unset = -1;
    if (atomic_compare_exchange_strong_explicit(&stage_cpu_options, &unset, opts,
            memory_order_relaxed, memory_order_relaxed)) {
        stage_cpu_publish(opts);
        LOG("[vk] CPU preparation experiments: mask %d (material cache mode %d)\n", opts, opts & CPU_OPTS_REUSE);
    } else opts = unset;
    return opts;
}
static inline int stage_cpu_opts(void) {
    int opts = atomic_load_explicit(&stage_cpu_options, memory_order_relaxed);
    return opts >= 0 ? opts : stage_cpu_opts_init();
}

// The material cache mode of the mask (0, 1 or 2)
static inline int stage_reuse_mode(void) { return stage_cpu_opts() & CPU_OPTS_REUSE; }
int vk_cpu_opts(void) { return stage_cpu_opts(); }

static void stage_cpu_command(int argc, char **argv, ControlReply *r) {
    if (argc > 2) { control_fail(r, CPU_OPTS_USAGE); return; }
    if (argc == 2) {
        char *end;
        unsigned long mask = strtoul(argv[1], &end, 10);
        if (!*argv[1] || *end || (mask & ~(unsigned long)CPU_OPTS_VALID) || (mask & CPU_OPTS_REUSE) == CPU_OPTS_REUSE) {
            control_fail(r, CPU_OPTS_USAGE);
            return;
        }
        atomic_store_explicit(&stage_cpu_options, (int)mask, memory_order_relaxed);
        stage_cpu_publish((int)mask);
    }
    control_field_int(r, "mask", stage_cpu_opts());
    control_field_int(r, "draws", (int64_t)draws_total);  // (cumulative: ms per draw in tools/swr_ab.py)
    control_field_int(r, "reuse_calls", (int)atomic_load_explicit(&stage_reuse_calls, memory_order_relaxed));
    control_field_int(r, "reuse_eligible", (int)atomic_load_explicit(&stage_reuse_eligible, memory_order_relaxed));
    control_field_int(r, "reuse_hits", (int)atomic_load_explicit(&stage_reuse_hits, memory_order_relaxed));
    uint64_t ww[5];
    vk_tex_ww_stats(ww);
    control_field_int(r, "tex_ww_skipped", (int)ww[0]);
    control_field_int(r, "tex_ww_written", (int)ww[1]);
    control_field_int(r, "tex_ww_missed", (int)ww[2]);
    control_field_int(r, "tex_ww_armed", (int)ww[3]);
    control_field_int(r, "tex_ww_refused", (int)ww[4]);
    // bit 512: draws and clears left out, passes left out, and the draws and clears that were let through, by layer
    control_field_int(r, "sb_skip_draws", (int64_t)atomic_load_explicit(&sb_skip_draws, memory_order_relaxed));
    control_field_int(r, "sb_skip_clears", (int64_t)atomic_load_explicit(&sb_skip_clears, memory_order_relaxed));
    control_field_int(r, "sb_skip_passes", (int64_t)atomic_load_explicit(&sb_skip_passes, memory_order_relaxed));
    for (int i = 0; i < 3; i++) {
        char key[32];
        snprintf(key, sizeof key, "sb_drawn_layer%d", i);
        control_field_int(r, key, (int64_t)atomic_load_explicit(&sb_drawn[i], memory_order_relaxed));
        snprintf(key, sizeof key, "sb_cleared_layer%d", i);
        control_field_int(r, key, (int64_t)atomic_load_explicit(&sb_cleared[i], memory_order_relaxed));
    }
}

static void stage_cpu_control_init(void) {
    static bool looked;  // (registered, or not asked for: the environment doesn't change)
    if (looked || !control_enabled()) return;
    looked = true;
    if (!getenv("SAVAGEWIND_VK_CPU_BENCH")) return;
    static const ControlCmd cmd[] = {{"cpuopts", "[mask]", "CPU preparation experiment mask", stage_cpu_command, 0}};
    control_register(cmd, 1);
}

static void stage_reuse_plan(Prog *p) {
    for (unsigned set = 0; set < 2; set++) {
        p->reuse_stage[set] = true;
        p->reuse_mask[set] = 0;
        for (int i = 0; i < p->nbinds; i++) {
            const VkBindingInfo *b = &p->binds[i];
            if (b->set != set) continue;
            bool buffer = b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            if (buffer && b->binding < 17) p->reuse_mask[set] |= 1u << b->binding;
            else if (!(buffer && (b->binding == 18 || b->binding == 19)) &&
                     !(b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32)) p->reuse_stage[set] = false;
        }
    }
}


// The push constants of a motion vector program (mvec.c MVEC_PUSH: the history offsets of the previous frame's
// constant buffers), in the layouts of its stages, their libraries and the program
static const VkPushConstantRange mvec_push_range = {VK_SHADER_STAGE_VERTEX_BIT, 0, MVEC_PUSH};
// The live HDR tonemap parameters (hdr.c vk_hdr_params: 5 vec4s), in the HDR tonemap variant's program layout.
static const VkPushConstantRange hdr_push_range = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, (uint32_t)sizeof(VkHdrParams)};

// A program can carry both ranges (the vertex motion-vector offsets and the fragment HDR parameters); their stages do
// not overlap, so both keep offset 0.
// (mvec & 2: a ray tracing capture variant, raytrace.h: its push constants follow the motion program's, in one range)
// With ray tracing on, the motion range is the capture variant's whole range too: a capture vertex library (192 bytes)
// is linked with the fragment library its program made, whose layout had the motion range (116). The libraries' push
// constants must be identically defined (VUID-VkGraphicsPipelineCreateInfo-pLibraries-06621); NVIDIA ran it all the
// same, AMD's RDNA 4 driver read through a pointer that went nowhere: a GPU page fault at the same address on the
// first frame drawn with ray tracing after a save loaded, in every ray tracing mode (#1262, #1277, #1291). And every
// layout, a program without motion vectors too: a capture library linked with a fragment library that declared no
// range (the shadow maps' draws, a scene draw without motion vectors) faulted next (#1262, an RX 9060 XT; the reporter
// found it in this function).
static int push_ranges(int mvec, bool hdr, VkPushConstantRange ranges[2]) {
    int n = 0;
    if ((mvec & 2) || rtr_on()) ranges[n++] = (VkPushConstantRange){VK_SHADER_STAGE_VERTEX_BIT, 0, RTR_PUSH_OFF + RTR_PUSH};
    else if (mvec) ranges[n++] = mvec_push_range;
    if (hdr) ranges[n++] = hdr_push_range;
    return n;
}

static VkPipelineLayout make_layout(const VkBindingInfo *binds, int nbinds, VkDescriptorSetLayout *set_layout, int nsets,
                                    VkShaderStageFlags s0, VkShaderStageFlags s1, int mvec, bool hdr) {
    set_layout[0] = vk_set_layout(binds, nbinds, 0, s0);
    if (nsets > 1) set_layout[1] = vk_set_layout(binds, nbinds, 1, s1);
    VkPushConstantRange ranges[2];
    int nr = push_ranges(mvec, hdr, ranges);
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = set_layout, .pushConstantRangeCount = (uint32_t)nr,
                                     .pPushConstantRanges = ranges};
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

static uint64_t hmix(uint64_t h, const void *p, size_t n);
// (SAVAGEWIND_VK_SHADER_STATS) each translated shader's guest address and hash, as save_glsl names its file and [draw]
// / [gpudraw] name a fragment shader: what the statistics of a pipeline built from it are logged under.
#define SI_TAGS 8192
static struct { const ShaderInfo *si; uint64_t addr, hash; } si_tags[SI_TAGS];
static pthread_mutex_t si_tag_lock = PTHREAD_MUTEX_INITIALIZER;
static void si_tag(const ShaderInfo *si, uint64_t addr) {
    if (!g_vk.shader_stats || !si || !addr) return;
    uint64_t h = hmix(1469598103934665603ull, (const void *)(uintptr_t)(addr + 0x30), 0x200);
    pthread_mutex_lock(&si_tag_lock);
    for (unsigned i = (unsigned)((uintptr_t)si >> 4) % SI_TAGS, k = 0; k < SI_TAGS; i = (i + 1) % SI_TAGS, k++)
        if (!si_tags[i].si || si_tags[i].si == si) { si_tags[i].si = si, si_tags[i].addr = addr, si_tags[i].hash = h; break; }
    pthread_mutex_unlock(&si_tag_lock);
}
static void si_name(const ShaderInfo *si, char *out, size_t n) {
    snprintf(out, n, "?");
    pthread_mutex_lock(&si_tag_lock);
    for (unsigned i = (unsigned)((uintptr_t)si >> 4) % SI_TAGS, k = 0; k < SI_TAGS && si_tags[i].si; i = (i + 1) % SI_TAGS, k++)
        if (si_tags[i].si == si) { snprintf(out, n, "%llx_%016llx", (unsigned long long)si_tags[i].addr, (unsigned long long)si_tags[i].hash); break; }
    pthread_mutex_unlock(&si_tag_lock);
}
static void save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!getenv("SAVAGEWIND_SAVE_MSL")) return;
    mkdir("build/glsl", 0755);
    char path[256];
    uint64_t h = addr ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(addr + 0x30), 0x200) : 0;  // ([draw]'s fs hash)
    snprintf(path, sizeof path, "build/glsl/%llx_%016llx_%s.glsl", (unsigned long long)addr, (unsigned long long)h, suffix);
    FILE *f = fopen(path, "w");
    if (f) { fputs(src, f); fclose(f); }
}

// (developer) SAVAGEWIND_LOAD_MSL=<dir>: a program whose shader has <dir>/<hash>_<cs|vs|fs>.glsl (the hash save_glsl
// names its file with, and [dispatch] / skipcs / [draw] use) is built from that GLSL instead of the translation: for
// measuring a change to one shader in the game. The file must keep the translation's bindings. If it does not compile,
// the translation is kept. One log line per shader replaced.
static ShaderInfo *load_glsl(ShaderInfo *si, uint64_t addr, const char *suffix);

#define LOAD_GLSL_MAX 64
static struct { const ShaderInfo *from; ShaderInfo *to; } load_glsl_tab[LOAD_GLSL_MAX];
static int nload_glsl;
static pthread_mutex_t load_glsl_lock = PTHREAD_MUTEX_INITIALIZER;
static ShaderInfo *load_glsl(ShaderInfo *si, uint64_t addr, const char *suffix) {
    static const char *dir; static int dir_set;
    if (!dir_set) { dir = getenv("SAVAGEWIND_LOAD_MSL"); dir_set = 1; }
    if (!dir || !*dir || !addr || !si || !si->msl) return si;
    pthread_mutex_lock(&load_glsl_lock);
    for (int i = 0; i < nload_glsl; i++)
        if (load_glsl_tab[i].from == si) {
            ShaderInfo *to = load_glsl_tab[i].to;
            pthread_mutex_unlock(&load_glsl_lock);
            return to;
        }
    uint64_t h = hmix(1469598103934665603ull, (const void *)(uintptr_t)(addr + 0x30), 0x200);
    char path[1024];
    snprintf(path, sizeof path, "%s/%016llx_%s.glsl", dir, (unsigned long long)h, suffix);
    FILE *f = fopen(path, "rb");
    if (!f) {
        pthread_mutex_unlock(&load_glsl_lock);
        return si;
    }
    char *src = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long sz = ftell(f);
        if (sz >= 0) {
            rewind(f);
            src = malloc((size_t)sz + 1);
            if (src) {
                size_t got = fread(src, 1, (size_t)sz, f);
                src[got] = '\0';
            }
        }
    }
    fclose(f);
    if (!src) {
        pthread_mutex_unlock(&load_glsl_lock);
        return si;
    }
    int stage = !strcmp(suffix, "cs") ? STAGE_COMPUTE : !strcmp(suffix, "vs") ? STAGE_VERTEX : STAGE_FRAGMENT;
    size_t n;
    uint32_t *spv = vk_glsl_to_spirv(src, stage, "load", &n);
    if (!spv) {
        LOG("[shader] %s %016llx: %s does not compile, the translation kept\n", suffix, (unsigned long long)h, path);
        free(src);
        pthread_mutex_unlock(&load_glsl_lock);
        return si;
    }
    free(spv);
    ShaderInfo *c = malloc(sizeof *c);
    *c = *si;
    c->msl = src;
    if (nload_glsl < LOAD_GLSL_MAX) {
        load_glsl_tab[nload_glsl].from = si;
        load_glsl_tab[nload_glsl].to = c;
        nload_glsl++;
    }
    LOG("[shader] %s %016llx: GLSL from %s\n", suffix, (unsigned long long)h, path);
    pthread_mutex_unlock(&load_glsl_lock);
    return c;
}

// One stage's SPIR-V module and bindings, per translated shader: programs share their vertex and fragment shaders
// (the same ShaderInfo, vk_translate_cached), so a stage seen in another program costs no SPIR-V load, reflection or
// module creation again.
typedef struct {
    const ShaderInfo *si;
    VkShaderModule m;
    int nbinds;
    VkBindingInfo binds[MAX_BIND];
    // graphics pipeline libraries (g_vk.gpl): the stage's descriptor set layout (set 0 vertex, 1 fragment), a pipeline
    // layout of it alone, and the stage's libraries by variant (gpl_stage_lib)
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout lib_layout;
    _Atomic uint64_t lib[8];
} StageBuild;
#define STAGE_TAB 8192
static StageBuild *stage_tab[STAGE_TAB];
static pthread_mutex_t stage_lock = PTHREAD_MUTEX_INITIALIZER;

static void stage_layouts(StageBuild *b, int stage);

// BOTW's distance blur (fs f7731492223eb16a): a half-size copy of the scene (fs 72cae01700's pass) is blended over the
// distant pixels by their depth, read at each pixel's own place, bilinearly. Where a castle or a ridge meets what is
// behind it, that read mixes both sides: a light rim inside the silhouette and a dark band outside it, the same at
// the game's own size (three pixels there) and, with everything else sharp, plain to see at high resolutions. The
// read takes the copy's four texels around the place weighted by how near their depth (the shader's own depth texture
// at each texel's centre) is to the pixel's: the blur stays, the other side's colour doesn't come in. Found by its translated source (the two reads and the sky test), compiled as
// a copy: the translation and its caches are untouched, and with another translation the blur is left as it is.
// SAVAGEWIND_NO_BLUR_EDGE_FIX=1: the game's own read.
#define BLUR_READ "textureLod(t1, vec2(uintBitsToFloat(r4), uintBitsToFloat(r5)), uintBitsToFloat(r7))"
static char *blur_edge_source(const ShaderInfo *si, int stage) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_NO_BLUR_EDGE_FIX") == NULL;
    if (!on || stage != STAGE_FRAGMENT || !si->msl || si->ntex != 2) return NULL;
    const char *s = si->msl, *read = strstr(s, BLUR_READ), *body = strstr(s, "void main()");
    if (!read || !body || strstr(read + 1, BLUR_READ) ||
        !strstr(s, "texture(t0, vec2(uintBitsToFloat(r4), uintBitsToFloat(r5)))") ||
        !strstr(s, ">= uintBitsToFloat(cb3[0][2])") || !strstr(s, "uniform sampler2D t1;"))
        return NULL;
    static const char fn[] =
        "// (SavageWind: the half-size copy's four texels around uv, weighted by their depth's nearness to this pixel's)\n"
        "vec4 sw_blur_read(vec2 uv, float lod) {\n"
        "  vec2 hs = vec2(textureSize(t1, 0)), p = uv * hs - 0.5, f = fract(p), base = (floor(p) + 0.5) / hs;\n"
        "  float d0 = textureLod(t0, uv, 0.0).x;\n"
        "  vec4 acc = vec4(0.0);\n"
        "  float wsum = 0.0;\n"
        "  for (int j = 0; j < 2; j++)\n"
        "    for (int i = 0; i < 2; i++) {\n"
        "      vec2 q = base + vec2(float(i), float(j)) / hs;\n"
        "      float r = abs(textureLod(t0, q, 0.0).x - d0) / max(d0, 1e-6) / 0.03;\n"
        "      float w = (i == 1 ? f.x : 1.0 - f.x) * (j == 1 ? f.y : 1.0 - f.y) / (1.0 + r * r);\n"
        "      acc += w * textureLod(t1, q, lod);\n"
        "      wsum += w;\n"
        "    }\n"
        "  return wsum > 1e-5 ? acc / wsum : textureLod(t1, uv, lod);\n"
        "}\n";
    size_t n = strlen(s), nr = strlen(BLUR_READ), nfn = sizeof fn - 1;
    const char *call = "sw_blur_read(vec2(uintBitsToFloat(r4), uintBitsToFloat(r5)), uintBitsToFloat(r7))";
    char *o = malloc(n + nfn + strlen(call) + 1);
    if (!o) return NULL;
    size_t a = (size_t)(body - s), b = (size_t)(read - s);
    memcpy(o, s, a);
    memcpy(o + a, fn, nfn);
    memcpy(o + a + nfn, body, b - a);
    strcpy(o + nfn + b, call);
    strcat(o + nfn + b, read + nr);
    static int nlog;
    if (nlog++ < 2) LOG("[blur] distance blur's half-size read made depth-aware\n");
    return o;
}

// BOTW's sun shadow masks: the shadow cascades blended over a band past each cut, with no pattern (cascade_blend.c,
// #1282; Beta 1's dithered cut left a grid of dots). On by default; SAVAGEWIND_CASCADE_BLEND=0: off.
// With nightly 202612012256, where it was on, whole sunlit slopes went into shadow in places (a Steam Deck and an RTX
// 3060 at 3342, 238, 2236 at 15:00, #1282). That shadow is the game's own cloud shadow, not something the blend
// draws: the light passes project a cloud map that scrolls with the wind over the ground (cb3[35..37]), and it darkens
// the same slopes with the blend off: in 3 of 4 sessions that start slowly (SAVAGEWIND_VK_NO_SPIRV_CACHE=1, 11 s of
// pre-warm) and, fainter, in 1 of 7 that start as usual (1.0 s). It came just the same with the blend's weight held at
// 1 and with one material shader given an unused variable. What that blend changed was the start: it rebuilt every
// forward material too, some 630 shaders the precompiled ones don't hold (2.4 s of pre-warm; about 17 sessions of 20
// had the shadow). It takes the deferred light passes alone now (cascade_blend.c): the start is the usual one, and of
// 5 sessions 1 had the shadow at that spot and 2 a faint one. Why the start decides whether a session's clouds cast
// shadows is not known, and those counts are small. On again since the user's play test (2026-12-02: no dots, no line).
static char *cascade_blend_source(const ShaderInfo *si, int stage) {
    static int on = -1;
    if (on < 0) on = !getenv("SAVAGEWIND_CASCADE_BLEND") || atoi(getenv("SAVAGEWIND_CASCADE_BLEND")) != 0;
    if (!on || stage != STAGE_FRAGMENT || !si->msl) return NULL;
    char *o = cascade_blend_glsl(si->msl);
    static int nlog;
    if (o && nlog++ < 8) LOG("[shadow] sun shadow cascades blended over a band past each cut\n");
    return o;
}

// BOTW's lighting passes for wet weather (fs 970f06ddc0d6fa0a, b19a04739cefe2b2 and dae9df4164496f40: the full-size
// composites it draws in place of three of its usual ones while it rains, the only ones reading cb3 rows 11-13 with
// cb5 [1].x and [2].x) light rain-wet stone as near a mirror, from the G-buffer's normal read one texel at a time. The
// normal maps' detail then turns into a highlight per pixel, on or off: on wet paving, a field of white specks that
// stir as the camera moves (#1335), more with anisotropic filtering (sharper normal maps) and with CAS. The normal read
// takes a small tent of its texel and the four beside it (half and an eighth each; a neighbour facing elsewhere, an
// edge, counts as the centre), its .w, the material bits, as read: the highlights keep their shape, the single-pixel
// ones fade. Dry weather draws other passes and is left as it is. Found by the read's decode (x * 2 - 1 of its first
// two channels) and those constants. SAVAGEWIND_NO_WET_SPECKLE_FIX=1: the game's own read.
static char *wet_speckle_source(const ShaderInfo *si, int stage) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_NO_WET_SPECKLE_FIX") == NULL;
    if (!on || stage != STAGE_FRAGMENT || !si->msl) return NULL;
    const char *s = si->msl, *body = strstr(s, "void main()");
    if (!body || strstr(s, "sampler2DArrayShadow") || !strstr(s, "cb3[11][0]") || !strstr(s, "cb3[13][2]") ||
        !strstr(s, "cb5[1][0]") || !strstr(s, "cb5[2][0]"))
        return NULL;
    for (const char *p = strstr(body, "{ vec4 t = texture(t"); p; p = strstr(p + 1, "{ vec4 t = texture(t")) {
        int tk, u, v, a, b, c, d, used = 0;
        if (sscanf(p, "{ vec4 t = texture(t%d, vec2(uintBitsToFloat(r%d), uintBitsToFloat(r%d)));%n", &tk, &u, &v, &used) != 3 || !used)
            continue;
        if (sscanf(p + used, " r%d = as_u(t[0]); r%d = as_u(t[1]); r%d = as_u(t[2]); r%d = as_u(t[3]);", &a, &b, &c, &d) != 4) continue;
        char want[48], da[112], db[112];
        snprintf(want, sizeof want, "uniform sampler2D t%d;", tk);
        snprintf(da, sizeof da, " r%d = floatBitsToUint(fma(uintBitsToFloat(r%d), uintBitsToFloat(0x40000000u), (-uintBitsToFloat(", a, a);
        snprintf(db, sizeof db, "fma(uintBitsToFloat(r%d), uintBitsToFloat(0x40000000u), (-uintBitsToFloat(", b);
        if (!strstr(s, want) || !strstr(p, da) || !strstr(p, db)) continue;
        static const char fn[] =
            "// (SavageWind: the wet lighting's normal read, a small tent over the texel and its four neighbours, .w as read)\n"
            "vec4 sw_wet_normal(sampler2D s, vec2 uv) {\n"
            "  vec4 c = texture(s, uv);\n"
            "  ivec2 sz = textureSize(s, 0), q = ivec2(uv * vec2(sz)), m = sz - 1;\n"
            "  vec3 n = c.xyz * 2.0 - 1.0, acc = 0.5 * c.xyz;\n"
            "  for (int i = 0; i < 4; i++) {\n"
            "    ivec2 o = i == 0 ? ivec2(1, 0) : i == 1 ? ivec2(-1, 0) : i == 2 ? ivec2(0, 1) : ivec2(0, -1);\n"
            "    vec3 e = texelFetch(s, clamp(q + o, ivec2(0), m), 0).xyz;\n"
            "    acc += 0.125 * (dot(e * 2.0 - 1.0, n) > 0.6 * length(n) * length(e * 2.0 - 1.0) ? e : c.xyz);\n"
            "  }\n"
            "  return vec4(acc, c.w);\n"
            "}\n";
        const char *call = p + strlen("{ vec4 t = ");
        size_t n = strlen(s), nfn = sizeof fn - 1;
        char *o = malloc(n + nfn + 32), *w = o;
        if (!o) return NULL;
        memcpy(w, s, (size_t)(body - s)); w += body - s;
        memcpy(w, fn, nfn); w += nfn;
        memcpy(w, body, (size_t)(call - body)); w += call - body;
        w += sprintf(w, "sw_wet_normal(");
        strcpy(w, call + strlen("texture("));
        static int nlog;
        if (nlog++ < 3) LOG("[rain] wet lighting's normal read (t%d) filtered over its four neighbours\n", tk);
        return o;
    }
    return NULL;
}

// BOTW's half-size rain pass (fs af30b64abfe4d6b0: world position from cb4 rows 43-45, a sky-cover map placed by cb4
// row 39) gives wet ground "drops": each blob of a world-space noise looks up a row of the same 64x64 noise at its own
// phase plus the game's clock (cb3 [20].y, 30 a second) * 1/8, its one texture read with a bias (-0.5). Lit by the wet
// composites as near a mirror, the blobs switch on and off from frame to frame: on wet planks and stone a field of
// ripples that crawl even with the camera still (#1335, the player didn't see them on the consoles). That read takes
// a higher level here, the drops' row averaged over a few of its texels: the ground keeps its wet sheen and the blobs
// fade in and out instead of flashing. SAVAGEWIND_NO_RAIN_SPARKLE_FIX=1: the game's read.
static char *rain_sparkle_source(int stage, const char *s) {
    static int on = -1;
    static float add = 2.5f;
    if (on < 0) {
        on = getenv("SAVAGEWIND_NO_RAIN_SPARKLE_FIX") == NULL;
        if (getenv("SAVAGEWIND_RAIN_SPARKLE_BIAS")) add = (float)atof(getenv("SAVAGEWIND_RAIN_SPARKLE_BIAS"));
    }
    if (!on || stage != STAGE_FRAGMENT || !s) return NULL;
    if (!strstr(s, "cb3[20][1]") || !strstr(s, "cb4[39][2]") || !strstr(s, "cb4[43][3]") || !strstr(s, "cb4[45][3]"))
        return NULL;
    const char *hit = NULL;
    int used = 0;
    for (const char *p = strstr(s, "{ vec4 t = texture(t"); p; p = strstr(p + 1, "{ vec4 t = texture(t")) {
        int tk, u, v, b, n = 0;
        if (sscanf(p, "{ vec4 t = texture(t%d, vec2(uintBitsToFloat(r%d), uintBitsToFloat(r%d)), uintBitsToFloat(r%d));%n",
                   &tk, &u, &v, &b, &n) == 4 && n) {
            if (hit) return NULL;  // (one biased read only: else not the pass this is for)
            hit = p, used = n;
        }
    }
    if (!hit) return NULL;
    const char *end = hit + used - strlen(");");  // (after the bias argument)
    char add_s[48];
    snprintf(add_s, sizeof add_s, " + %.3ff", add);
    size_t n = strlen(s);
    char *o = malloc(n + sizeof add_s), *w = o;
    if (!o) return NULL;
    memcpy(w, s, (size_t)(end - s)); w += end - s;
    w += sprintf(w, "%s", add_s);
    strcpy(w, end);
    static int nlog;
    if (nlog++ < 3) LOG("[rain] wet ground's drop flashes read %.2f levels softer\n", add);
    return o;
}

// BOTW's heat haze (fs f1d0967087d7b48b: Death Mountain, Goron City, around lava) bends the scene by a 32x32 noise
// placed in perspective (t1 at v0.zw / w) and softens it by reading the scene's copy with a bias, log2 of 1 + its
// strength (from depth) times cb3 [0].y - 1. The copy has two levels, the game's own 2x2 downsample in the second, so
// where the haze is strong the picture is that half-size level magnified: 800x450 on the console, 1920x1080 at 4K. Next
// to the scene at the window's resolution the hazed ground and air looked drawn at a lower resolution. The read takes
// the first level instead, four bilinear taps around the place spread over about the texels the biased level would
// have covered: the same softening, at the scene's resolution. Found by the biased read and the noise's perspective
// placement. SAVAGEWIND_NO_HAZE_FIX=1: the game's own read.
static char *heat_haze_source(const ShaderInfo *si, int stage) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_NO_HAZE_FIX") == NULL;
    if (!on || stage != STAGE_FRAGMENT || !si->msl || si->ntex != 3) return NULL;
    const char *s = si->msl, *body = strstr(s, "void main()");
    if (!body || !strstr(s, "v0[2] * gl_FragCoord.w") || !strstr(s, "v0[3] * gl_FragCoord.w") || !strstr(s, "log2(") ||
        !strstr(s, "cb3[0][1]") || !strstr(s, "cb3[1][2]") || !strstr(s, "cb3[1][3]"))
        return NULL;
    const char *hit = NULL;
    int tk = -1;
    for (const char *p = strstr(body, "{ vec4 t = texture(t"); p; p = strstr(p + 1, "{ vec4 t = texture(t")) {
        int k, u, v, b, n = 0;
        if (sscanf(p, "{ vec4 t = texture(t%d, vec2(uintBitsToFloat(r%d), uintBitsToFloat(r%d)), uintBitsToFloat(r%d));%n",
                   &k, &u, &v, &b, &n) == 4 && n) {
            if (hit) return NULL;  // (one biased read only: else not the pass this is for)
            hit = p, tk = k;
        }
    }
    char want[40];
    snprintf(want, sizeof want, "uniform sampler2D t%d;", tk);
    if (!hit || !strstr(s, want)) return NULL;
    static const char fn[] =
        "// (SavageWind: the haze's biased read of the scene copy, taken from its first level over the same texels)\n"
        "vec4 sw_haze_read(sampler2D s, vec2 uv, float bias) {\n"
        "  float lod = clamp(bias, 0.0, float(textureQueryLevels(s) - 1));\n"
        "  vec2 d = 0.75 * (exp2(lod) - 1.0) / vec2(textureSize(s, 0));\n"
        "  return 0.25 * (textureLod(s, uv + vec2(-d.x, -d.y), 0.0) + textureLod(s, uv + vec2(d.x, -d.y), 0.0) +\n"
        "                 textureLod(s, uv + vec2(-d.x, d.y), 0.0) + textureLod(s, uv + vec2(d.x, d.y), 0.0));\n"
        "}\n";
    const char *call = hit + strlen("{ vec4 t = ");
    size_t n = strlen(s), nfn = sizeof fn - 1;
    char *o = malloc(n + nfn + 32), *w = o;
    if (!o) return NULL;
    memcpy(w, s, (size_t)(body - s)); w += body - s;
    memcpy(w, fn, nfn); w += nfn;
    memcpy(w, body, (size_t)(call - body)); w += call - body;
    w += sprintf(w, "sw_haze_read(");
    strcpy(w, call + strlen("texture("));
    static int nlog;
    if (nlog++ < 3) LOG("[haze] heat haze's read of the scene (t%d) taken at full resolution\n", tk);
    return o;
}

// The dissolve of BOTW's materials (Link when he warps, among others): a noise volume is read at the position times
// uking_const_proc_discard_scale2, and again moved by that value times scale3, which draws rings. Version 1.9.0's files
// don't agree on where the scales are. A value new in the shared block (uking_dynamic_resolution_ratio, float 17) moved
// them from floats 17-19 to 18-20 in every shader archive but uking_mat, whose shaders still read 17-19, and the game
// writes the new places: scale2 got scale1's value and scale3 got scale2's, smooth blobs instead of rings (#1850). They
// are read where the game writes them. Found by its five products (one, three and one, next to a noise volume, and
// nothing at float 20, which the new layout's shaders would read). SAVAGEWIND_NO_DISSOLVE_FIX=1: the game's own read.
static char *dissolve_source(int stage, const char *s) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_NO_DISSOLVE_FIX") == NULL;
    if (!on || stage != STAGE_FRAGMENT || !s || !strstr(s, "uniform sampler3D ") || strstr(s, "cb6[5][0]")) return NULL;
    static const char *const from[3] = {"* uintBitsToFloat(cb6[4][1])", "* uintBitsToFloat(cb6[4][2])",
                                        "* uintBitsToFloat(cb6[4][3])"};
    static const char *const to[3] = {"* uintBitsToFloat(cb6[4][2])", "* uintBitsToFloat(cb6[4][3])",
                                      "* uintBitsToFloat(cb6[5][0])"};
    static const int want[3] = {1, 3, 1};
    for (int i = 0; i < 3; i++) {
        char any[16];
        int n = 0, all = 0;
        snprintf(any, sizeof any, "cb6[4][%d]", i + 1);
        for (const char *p = s; (p = strstr(p, from[i])); p++) n++;
        for (const char *p = s; (p = strstr(p, any)); p++) all++;
        if (n != want[i] || all != n) return NULL;
    }
    char *o = strdup(s);
    if (!o) return NULL;
    for (int i = 2; i >= 0; i--)  // (the last first: each one's new place is the next one's old place)
        for (char *p = o; (p = strstr(p, from[i])); p++) memcpy(p, to[i], strlen(to[i]));
    static int nlog;
    if (nlog++ < 3) LOG("[dissolve] a material's dissolve scales read where the game writes them\n");
    return o;
}

// The translated source with the fixes above, or NULL for the translation as it is (stage_build and warm_module: the
// same source, else the precompiled library never matches).
static char *fixed_source(const ShaderInfo *si, int stage) {
    char *o = blur_edge_source(si, stage);
    if (!o) o = wet_speckle_source(si, stage);
    if (!o) o = heat_haze_source(si, stage);
    char *r = rain_sparkle_source(stage, o ? o : si->msl);  // (on top of the others: one pass may take two)
    if (r) { free(o); o = r; }
    if (!o) o = cascade_blend_source(si, stage);
    r = dissolve_source(stage, o ? o : si->msl);  // (on top too)
    if (r) { free(o); o = r; }
    return o;
}

static StageBuild *stage_build(const ShaderInfo *si, int stage, const char *name) {
    uint32_t slot = (uint32_t)(((uintptr_t)si >> 4) * 0x9E3779B1u) & (STAGE_TAB - 1);
    pthread_mutex_lock(&stage_lock);
    for (int probe = 0; probe < STAGE_TAB && stage_tab[slot]; probe++, slot = (slot + 1) & (STAGE_TAB - 1))
        if (stage_tab[slot]->si == si) { StageBuild *b = stage_tab[slot]; pthread_mutex_unlock(&stage_lock); return b; }
    pthread_mutex_unlock(&stage_lock);
    size_t n = 0;
    char *fixed = fixed_source(si, stage);
    uint32_t *spv = vk_glsl_to_spirv(fixed ? fixed : si->msl, stage, name, &n);
    free(fixed);
    if (!spv) return NULL;
    StageBuild *b = calloc(1, sizeof *b);
    b->si = si;
    b->nbinds = vk_reflect(spv, n, b->binds, MAX_BIND);
    b->m = vk_module(spv, n);
    free(spv);
    if (!b->m) { free(b); return NULL; }
    if (g_vk.gpl) stage_layouts(b, stage);
    pthread_mutex_lock(&stage_lock);
    for (int probe = 0; probe < STAGE_TAB; probe++, slot = (slot + 1) & (STAGE_TAB - 1)) {
        if (stage_tab[slot] && stage_tab[slot]->si == si) {  // (another thread built it meanwhile)
            StageBuild *o = stage_tab[slot];
            pthread_mutex_unlock(&stage_lock);
            vkDestroyShaderModule(g_vk.dev, b->m, NULL);
            if (b->lib_layout) vkDestroyPipelineLayout(g_vk.dev, b->lib_layout, NULL);
            if (b->set_layout) vkDestroyDescriptorSetLayout(g_vk.dev, b->set_layout, NULL);
            free(b);
            return o;
        }
        if (!stage_tab[slot]) { stage_tab[slot] = b; break; }
    }
    pthread_mutex_unlock(&stage_lock);
    return b;  // (a full table keeps it out: built again next time, nothing goes wrong)
}

// A program's modules, bindings and layout, per pair of translated shaders: Progs with the same stages (the same
// shaders at other addresses, after an in-place reboot) and the pipeline pre-warm share them, and the pipelines
// made for one fit the others (same layout object).
typedef struct ProgBuild {
    const ShaderInfo *vi, *fi;
    StageBuild *v, *f;
    VkShaderModule vs, fs;
    int nbinds;
    VkBindingInfo binds[MAX_BIND];
    VkDescriptorSetLayout set_layout[2];
    VkPipelineLayout layout;
    struct ProgBuild *next;
} ProgBuild;
#define PB_TAB 4096
static ProgBuild *pb_tab[PB_TAB];
static pthread_mutex_t pb_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t pair_slot(const void *a, const void *b) {
    uint64_t h = ((uint64_t)(uintptr_t)a * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)(uintptr_t)b * 0xC2B2AE3D27D4EB4Full);
    return (uint32_t)(h ^ (h >> 29));
}

// The game's constant buffers (c3 on) of a draw program are dynamic uniform buffers: the copy's offset goes with
// vkCmdBindDescriptorSets instead of into the set. A draw's copies sit at new offsets almost every draw (per-object
// constants), which made its sets differ every draw (~4000 allocated and written a frame in the open world); now draws
// with the same textures and copy sizes share them. Vertex stage first, up to the device's limit for a layout
// (NVIDIA: 15). SAVAGEWIND_VK_NO_UBO_DYNAMIC=1: off.
static bool ubo_dynamic_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_VK_NO_UBO_DYNAMIC") == NULL;
    return on;
}
static void ubo_dynamic_mark(VkBindingInfo *b, int n) {
    if (!ubo_dynamic_on()) return;
    uint32_t lim = g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic, k = 0;
    if (lim > 32) lim = 32;
    for (int i = 0; i < n; i++) k += b[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;  // (picked by a stage already)
    for (uint32_t set = 0; set < 2; set++)
        for (int i = 0; i < n && k < lim; i++)
            if (b[i].set == set && b[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b[i].binding >= 3 && b[i].binding < 17) {
                b[i].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                k++;
            }
}

// The same for one stage's own set (graphics pipeline libraries: a stage's set layout is made before the stage it pairs
// with is known, so each set gets a fixed share of the layout's limit: the vertex set half, rounded up, the fragment set
// the rest).
static void ubo_dynamic_mark_stage(VkBindingInfo *b, int n, uint32_t set) {
    if (!ubo_dynamic_on()) return;
    // Turnip (Mesa 26.2, Adreno 740) reads a dynamic uniform buffer of an independently made fragment library from set
    // 0's descriptors instead of its own set 1: BOTW's lighting tables came out as NaN, a white screen. That set stays
    // static there; vertex libraries and whole pipelines keep dynamic ones. tools/test_vk_gpl_dynamic.c shows it
    // without the game.
    if (g_vk.turnip && set == 1) return;
    uint32_t lim = g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic, k = 0;
    if (lim > 32) lim = 32;
    uint32_t share = set == 0 ? (lim + 1) / 2 : lim / 2;
    for (int i = 0; i < n && k < share; i++)
        if (b[i].set == set && b[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b[i].binding >= 3 && b[i].binding < 17) {
            b[i].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            k++;
        }
}

static const ProgBuild *prog_build_peek(const ShaderInfo *vi, const ShaderInfo *fi) {  // (built already, or NULL)
    uint32_t slot = pair_slot(vi, fi) & (PB_TAB - 1);
    pthread_mutex_lock(&pb_lock);
    ProgBuild *b = pb_tab[slot];
    while (b && !(b->vi == vi && b->fi == fi)) b = b->next;
    pthread_mutex_unlock(&pb_lock);
    return b;
}

// NULL when a stage does not compile. *made: built by this call (else found).
static const ProgBuild *prog_build(const ShaderInfo *vi, const ShaderInfo *fi, bool *made) {
    *made = false;
    uint32_t slot = pair_slot(vi, fi) & (PB_TAB - 1);
    pthread_mutex_lock(&pb_lock);
    ProgBuild *b = pb_tab[slot];
    while (b && !(b->vi == vi && b->fi == fi)) b = b->next;
    pthread_mutex_unlock(&pb_lock);
    if (b) return b;
    StageBuild *v = stage_build(vi, STAGE_VERTEX, "vs");
    StageBuild *f = v ? stage_build(fi, STAGE_FRAGMENT, "fs") : NULL;
    if (!v || !f) return NULL;
    b = calloc(1, sizeof *b);
    b->vi = vi;
    b->fi = fi;
    b->v = v;
    b->f = f;
    b->nbinds = v->nbinds;
    memcpy(b->binds, v->binds, sizeof v->binds[0] * (size_t)v->nbinds);
    int nf = f->nbinds < MAX_BIND - b->nbinds ? f->nbinds : MAX_BIND - b->nbinds;
    memcpy(b->binds + b->nbinds, f->binds, sizeof f->binds[0] * (size_t)nf);
    b->nbinds += nf;
    b->vs = v->m;
    b->fs = f->m;
    if (g_vk.gpl && v->set_layout && f->set_layout) {  // (the libraries' sets: "identically defined" by being the same;
        b->set_layout[0] = v->set_layout;               //  their dynamic uniform buffers were picked per stage, stage_layouts)
        b->set_layout[1] = f->set_layout;
        int mv = (vi->mvec || fi->mvec) | (vi->rt_cap ? 2 : 0);
        bool hp = fi->hdr;
        VkPushConstantRange ranges[2];
        int nr = push_ranges(mv, hp, ranges);
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                         .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT, .setLayoutCount = 2,
                                         .pSetLayouts = b->set_layout, .pushConstantRangeCount = (uint32_t)nr,
                                         .pPushConstantRanges = ranges};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &b->layout));
    } else {
        ubo_dynamic_mark(b->binds, b->nbinds);
        b->layout = make_layout(b->binds, b->nbinds, b->set_layout, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                (vi->mvec || fi->mvec) | (vi->rt_cap ? 2 : 0), fi->hdr);
    }
    pthread_mutex_lock(&pb_lock);
    ProgBuild *o = pb_tab[slot];
    while (o && !(o->vi == vi && o->fi == fi)) o = o->next;
    if (!o) { b->next = pb_tab[slot]; pb_tab[slot] = b; }
    pthread_mutex_unlock(&pb_lock);
    if (o) {  // (another thread built it meanwhile)
        vkDestroyPipelineLayout(g_vk.dev, b->layout, NULL);
        if (b->set_layout[0] != v->set_layout)
            for (int i = 0; i < 2; i++) vkDestroyDescriptorSetLayout(g_vk.dev, b->set_layout[i], NULL);
        free(b);
        return o;
    }
    *made = true;
    return b;
}

static void compile_program(void *arg) {
    Prog *p = arg;
    uint64_t pt0 = SDL_GetTicksNS();
    SW_ZONE("compile program");
    bool made;
    const ProgBuild *b = prog_build(p->vi, p->fi, &made);
    if (!b) { atomic_store(&p->state, 2); return; }
    p->nbinds = b->nbinds;
    memcpy(p->binds, b->binds, sizeof b->binds[0] * (size_t)b->nbinds);
    prog_index_sets(p);
    stage_reuse_plan(p);
    p->vs = b->vs;
    p->fs = b->fs;
    p->set_layout[0] = b->set_layout[0];
    p->set_layout[1] = b->set_layout[1];
    p->layout = b->layout;
    p->stages.v = b->v;
    p->stages.f = b->f;
    if (made) {
        atomic_fetch_add(&stat_compiles, 1);
        atomic_fetch_add(&prof_c_prog, SDL_GetTicksNS() - pt0); atomic_fetch_add(&prof_c_nprog, 1);
        perfcount_add(PC_BUILDS, 1); perfcount_add(PC_BUILD_NS, SDL_GetTicksNS() - pt0);
    } else {
        atomic_fetch_add(&stat_warm, 1);
    }
    atomic_store(&p->state, 1);
}

// SAVAGEWIND_SHADER_DUMP=1: the Maxwell code of shaders that fail to translate -> build/shaders/<stage>_<addr>.bin
// (from the shader's first word, at most 64 KB: past its end is other data)
static void dump_failed_shader(uint64_t code, uint64_t max, const char *stage) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_SHADER_DUMP") != NULL;
    if (!on || !code) return;
    mkdir("build/shaders", 0755);
    char path[96];
    snprintf(path, sizeof path, "build/shaders/%s_%llx.bin", stage, (unsigned long long)code);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite((const void *)(uintptr_t)code, 1, max && max < 0x10000 ? max : 0x10000, f);
    fclose(f);
}

// (debugging) Fragment shaders named in an env list (comma-separated): an fs hash (the [draw] log's), or
// w<pc hex>=<word hex>, the shaders whose instruction at that pc (as the saved GLSL numbers them) is that word; the
// latter does not need a run to learn the hash first.
typedef struct { uint64_t v; uint32_t pc; bool word; } FsSel;

static int fs_sel_parse(const char *p, FsSel *out, int max) {
    int n = 0;
    while (p && *p && n < max) {
        const char *q = p;
        FsSel f = {0};
        if (*p == 'w') { f.word = true; f.pc = (uint32_t)strtoul(p + 1, (char **)&p, 16); if (*p == '=') p++; }
        f.v = strtoull(p, (char **)&p, 16);
        out[n++] = f;
        while (*p == ',') p++;
        if (p == q) break;
    }
    return n;
}

static bool fs_sel_match(const FsSel *f, uint64_t code, uint64_t hash) {
    if (!f->word) return f->v == hash;
    return code && f->pc % 32 && f->pc < 0x10000 && ((const uint64_t *)(uintptr_t)(code + 0x80))[f->pc / 8] == f->v;
}

static void translate_program(void *arg) {
    Prog *p = arg;
    uint64_t pt0 = SDL_GetTicksNS();
    SW_ZONE("translate shaders");
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    pthread_mutex_lock(&translate_lock);
    maxwell_lean_now = p->lean;
    {   // SAVAGEWIND_DBG_FS=<fs code addr hex>:<pc hex>:<reg>: that register after that instruction, as every output
        // (pc ffffffff: 1.0, where the shader runs at all), as in renderer.m. The shader can also be named
        // w<pc hex>=<word hex> (see FsSel) in place of its address, which changes from run to run.
        static unsigned long long dbg_addr;
        static unsigned dbg_pc;
        static int dbg_reg, parsed;
        static FsSel sel;
        if (!parsed) {
            parsed = 1;
            const char *e = getenv("SAVAGEWIND_DBG_FS");
            if (e && *e == 'w') { fs_sel_parse(e, &sel, 1); e = strchr(e, ':'); if (e) sscanf(e, ":%x:%d", &dbg_pc, &dbg_reg); }
            else if (e) sscanf(e, "%llx:%x:%d", &dbg_addr, &dbg_pc, &dbg_reg);
        }
        if (sel.word) dbg_addr = fs_sel_match(&sel, p->code[1], 0) ? p->code[1] : 0;
        maxwell_dbg_code = dbg_addr ? (const uint8_t *)(uintptr_t)dbg_addr : NULL;
        maxwell_dbg_pc = dbg_pc;
        maxwell_dbg_reg = dbg_reg;
    }
    const uint8_t *vcode = (const uint8_t *)(uintptr_t)p->code[0], *fcode = (const uint8_t *)(uintptr_t)p->code[1];
    vk_key_normalize(vcode, STAGE_VERTEX, &p->vkey);
    p->vi = vk_translate_cached(vcode, p->cmax[0], STAGE_VERTEX, &p->vkey);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        vk_key_normalize(fcode, STAGE_FRAGMENT, &p->fkey);
        p->fi = vk_translate_cached(fcode, p->cmax[1], STAGE_FRAGMENT, &p->fkey);
    }
    maxwell_lean_now = -1;
    pthread_mutex_unlock(&translate_lock);
    {   // the normalized keys rest on the SPH naming every input the code reads (vk_key_normalize)
        static int told;
        uint32_t vin = vk_sph_inputs(vcode, STAGE_VERTEX), fin = vk_sph_inputs(fcode, STAGE_FRAGMENT);
        if (((p->vi->msl && (p->vi->attr_mask & ~vin)) || (p->fi && p->fi->msl && (p->fi->attr_mask & ~fin))) && told++ < 10)
            LOG("[shader] inputs read outside the SPH's: vs %#x of %#x, fs %#x of %#x (code %llx %llx)\n", p->vi->attr_mask, vin,
                p->fi ? p->fi->attr_mask : 0, fin, (unsigned long long)p->code[0], (unsigned long long)p->code[1]);
    }
    atomic_fetch_add(&prof_c_tr, SDL_GetTicksNS() - pt0); atomic_fetch_add(&prof_c_ntr, 1);
    perfcount_add(PC_BUILDS, 1); perfcount_add(PC_BUILD_NS, SDL_GetTicksNS() - pt0);
    if (!p->vi->msl) {
        LOG("[shader] VS translate failed: %s (code %llx)\n", p->vi->error, (unsigned long long)p->code[0]);
        dump_failed_shader(p->code[0], p->cmax[0], "vs");
        atomic_store(&p->state, 2);
        return;
    }
    if (!p->fi->msl) {
        LOG("[shader] FS translate failed: %s (code %llx)\n", p->fi->error, (unsigned long long)p->code[1]);
        dump_failed_shader(p->code[1], p->cmax[1], "fs");
        atomic_store(&p->state, 2);
        return;
    }
    p->vi = load_glsl(p->vi, p->code[0], "vs");
    p->fi = load_glsl(p->fi, p->code[1], "fs");
    p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
    save_glsl(p->vi->msl, p->code[0], "vs");
    save_glsl(p->fi->msl, p->code[1], "fs");
    si_tag(p->vi, p->code[0]);
    si_tag(p->fi, p->code[1]);
    run_job(compile_program, p);
}

// Asynchronous shaders: a program whose translations are in memory and whose modules are built (the pre-warm made
// them, or another program shares the stages) is ready at once. Queued like any other, its draws were skipped until
// the translator thread got to it: ~4500 draws in the 2 s after Continue, warm caches and all (the dense grass and
// cloud layers missing for a moment, the scene looked flat). Only real translations and compiles wait on the threads.
static bool program_ready_now(Prog *p) {
    static int dbg = -1;  // (SAVAGEWIND_DBG_FS changes translations: always through the translator thread)
    if (dbg < 0) dbg = getenv("SAVAGEWIND_DBG_FS") != NULL;
    if (dbg) return false;
    maxwell_lean_now = p->lean;  // (the ids of its kind of translation)
    ShaderInfo *vi = vk_translate_peek((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], STAGE_VERTEX, &p->vkey);
    ShaderKey fk = p->fkey;
    if (vi) fk.vs_out_mask = vi->out_mask;
    ShaderInfo *fi = vi && vi->msl ? vk_translate_peek((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], STAGE_FRAGMENT, &fk) : NULL;
    maxwell_lean_now = -1;
    if (!fi || !fi->msl || !prog_build_peek(vi, fi)) return false;
    p->fkey = fk;
    p->vi = vi;
    p->fi = fi;
    p->vs_uses_vid = strstr(vi->msl, "gl_VertexIndex") != NULL;
    compile_program(p);  // (finds the built modules: no compile)
    return true;
}

// Programs and pipelines (pipe_tab below) are open-addressing tables grown, rehashed, at half load: a fixed table
// filled up after about three hours of play (every slot holding another key), and the probe loop never ended.
#define PROG_TAB 4096  // (the first size)
typedef struct { uint64_t key; Prog *prog; } ProgSlot;
static ProgSlot *prog_tab;
static uint32_t prog_cap, prog_n;
static uint32_t prog_slot_of(uint64_t h, uint32_t cap) { return (uint32_t)(h ^ (h >> 31)) & (cap - 1); }
static void prog_tab_grow(void) {
    uint32_t cap = prog_cap ? prog_cap * 2 : PROG_TAB;
    ProgSlot *nt = calloc(cap, sizeof *nt);
    if (!nt) { LOG("FATAL: program table: out of memory (%u slots)\n", cap); abort(); }
    for (uint32_t i = 0; i < prog_cap; i++) {
        if (!prog_tab[i].key) continue;
        uint32_t s = prog_slot_of(prog_tab[i].key, cap);
        while (nt[s].key) s = (s + 1) & (cap - 1);
        nt[s] = prog_tab[i];
    }
    if (prog_cap) LOG("[vk] program table: %u programs, %u -> %u slots\n", prog_n, prog_cap, cap);
    free(prog_tab);
    prog_tab = nt;
    prog_cap = cap;
}

// The last program and pipeline draw_ looked up (consecutive draws mostly repeat them; cleared by vk_exec_reset). Two
// programs: the game's, and their motion vector variants (a draw of a motion pass looks up both; one memo for both
// missed every time).
static struct { uint64_t code[2]; ShaderKey vk; uint8_t rt[sizeof ((ShaderKey *)0)->rt_kind], mvec_rt, lean; Prog *p; } prog_memo[2];

static Prog *get_program_(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey);
static Prog *get_program(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    if (!(np->stage_mask & 1) || !(np->stage_mask & 2)) return NULL;
    __typeof__(prog_memo[0]) *m = &prog_memo[fkey->mvec_rt != 0];
    if (m->p && m->code[0] == np->stages[0].code_addr && m->code[1] == np->stages[1].code_addr &&
        !memcmp(&m->vk, vkey, sizeof *vkey) && !memcmp(m->rt, fkey->rt_kind, sizeof m->rt) && m->mvec_rt == fkey->mvec_rt &&
        m->lean == (uint8_t)(OPT_VAL(XLATE_LEAN) & MAXWELL_LEAN_ALL))
        return m->p;
    Prog *p = get_program_(np, vkey, fkey);
    m->code[0] = np->stages[0].code_addr;
    m->code[1] = np->stages[1].code_addr;
    m->vk = *vkey;
    memcpy(m->rt, fkey->rt_kind, sizeof m->rt);
    m->mvec_rt = fkey->mvec_rt;
    m->lean = p ? p->lean : (uint8_t)(OPT_VAL(XLATE_LEAN) & MAXWELL_LEAN_ALL);
    m->p = p;
    return p;
}

static Prog *get_program_(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) { uint64_t a = np->stages[i].code_addr; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    const uint8_t *vb = (const uint8_t *)vkey;  // (8 bytes a step)
    size_t i = 0;
    for (uint64_t w; i + 8 <= sizeof *vkey; i += 8) { memcpy(&w, vb + i, 8); h = (h ^ w) * 0x100000001B3ull; h ^= h >> 29; }
    for (; i < sizeof *vkey; i++) { h ^= vb[i]; h *= 0x100000001B3ull; }
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
    h ^= fkey->mvec_rt; h *= 0x100000001B3ull;  // (a motion vector program's output: the pass's motion target slot)
    // (benchopt xlate_lean: a translation without some of the lean forms is a program of its own, so each kind can
    // be drawn in one run, on the same frozen frame)
    uint8_t lean = (uint8_t)(OPT_VAL(XLATE_LEAN) & MAXWELL_LEAN_ALL);
    if (lean != MAXWELL_LEAN_ALL) { h ^= 0x6c65616e00ull + lean; h *= 0x100000001B3ull; }
    if (!h) h = 1;
    if (!prog_tab) prog_tab_grow();
    uint32_t slot = prog_slot_of(h, prog_cap);
    while (prog_tab[slot].key && prog_tab[slot].key != h) slot = (slot + 1) & (prog_cap - 1);
    if (prog_tab[slot].key) return prog_tab[slot].prog;
    if ((prog_n + 1) * 2 > prog_cap) {  // (an insertion: grow first, then find the slot again in the new table)
        prog_tab_grow();
        slot = prog_slot_of(h, prog_cap);
        while (prog_tab[slot].key) slot = (slot + 1) & (prog_cap - 1);
    }
    Prog *p = calloc(1, sizeof *p);
    prog_tab[slot].key = h;
    prog_tab[slot].prog = p;
    prog_n++;
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
    }
    p->vkey = *vkey;
    p->fkey = *fkey;
    p->lean = lean;
    if (!sync_shaders() && program_ready_now(p)) return p;
    run_translate(translate_program, p);
    return p;
}

// ================================================================== vertex formats / fixed function tables
static int attr_kind(uint32_t fmt) {
    switch (fmt) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20: case 0x23:
    case 0x27: case 0x2C: case 0x2F: case 0x3E:
        return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21: case 0x24:
    case 0x28: case 0x2D: case 0x30: case 0x6A:
        return 1;
    // integer-to-float formats (R8_UI2F 0x51 .. RGBA32_I2F 0x68, RGB10A2_UI2F / _I2F): fetched as integers, the
    // shader converts (USCALED / SSCALED vertex formats are optional in Vulkan)
    case 0x51: case 0x53: case 0x55: case 0x57: case 0x59: case 0x5B: case 0x5D: case 0x5F: case 0x61: case 0x63:
    case 0x65: case 0x67: case 0x6B:
        return 4;
    case 0x52: case 0x54: case 0x56: case 0x58: case 0x5A: case 0x5C: case 0x5E: case 0x60: case 0x62: case 0x64:
    case 0x66: case 0x68: case 0x6C:
        return 3;
    default: return 0;
    }
}

static VkFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return VK_FORMAT_R8_UNORM;
    case 0x02: return VK_FORMAT_R8_SNORM;
    case 0x03: return VK_FORMAT_R8_UINT;
    case 0x04: return VK_FORMAT_R8_SINT;
    case 0x05: return VK_FORMAT_R16_SFLOAT;
    case 0x06: return VK_FORMAT_R16_UNORM;
    case 0x07: return VK_FORMAT_R16_SNORM;
    case 0x08: return VK_FORMAT_R16_UINT;
    case 0x09: return VK_FORMAT_R16_SINT;
    case 0x0A: return VK_FORMAT_R32_SFLOAT;
    case 0x0B: return VK_FORMAT_R32_UINT;
    case 0x0C: return VK_FORMAT_R32_SINT;
    case 0x0D: return VK_FORMAT_R8G8_UNORM;
    case 0x0E: return VK_FORMAT_R8G8_SNORM;
    case 0x0F: return VK_FORMAT_R8G8_UINT;
    case 0x10: return VK_FORMAT_R8G8_SINT;
    case 0x11: return VK_FORMAT_R16G16_SFLOAT;
    case 0x12: return VK_FORMAT_R16G16_UNORM;
    case 0x13: return VK_FORMAT_R16G16_SNORM;
    case 0x14: return VK_FORMAT_R16G16_UINT;
    case 0x15: return VK_FORMAT_R16G16_SINT;
    case 0x16: return VK_FORMAT_R32G32_SFLOAT;
    case 0x17: return VK_FORMAT_R32G32_UINT;
    case 0x18: return VK_FORMAT_R32G32_SINT;
    case 0x19: return VK_FORMAT_R8G8B8_UNORM;
    case 0x1A: return VK_FORMAT_R8G8B8_SNORM;
    case 0x1B: return VK_FORMAT_R8G8B8_UINT;
    case 0x1C: return VK_FORMAT_R8G8B8_SINT;
    case 0x1D: return VK_FORMAT_R16G16B16_SFLOAT;
    case 0x1E: return VK_FORMAT_R16G16B16_UNORM;
    case 0x1F: return VK_FORMAT_R16G16B16_SNORM;
    case 0x20: return VK_FORMAT_R16G16B16_UINT;
    case 0x21: return VK_FORMAT_R16G16B16_SINT;
    case 0x22: return VK_FORMAT_R32G32B32_SFLOAT;
    case 0x23: return VK_FORMAT_R32G32B32_UINT;
    case 0x24: return VK_FORMAT_R32G32B32_SINT;
    case 0x25: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x26: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x27: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x28: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x29: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x2A: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x2B: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x2C: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x2D: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x2E: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x2F: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x30: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x3E: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x6A: return VK_FORMAT_A2B10G10R10_SINT_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    // integer-to-float: the integer format (attr_kind 3 / 4 makes the shader convert)
    case 0x51: return VK_FORMAT_R8_UINT;
    case 0x52: return VK_FORMAT_R8_SINT;
    case 0x53: return VK_FORMAT_R16_UINT;
    case 0x54: return VK_FORMAT_R16_SINT;
    case 0x55: return VK_FORMAT_R32_UINT;
    case 0x56: return VK_FORMAT_R32_SINT;
    case 0x57: return VK_FORMAT_R8G8_UINT;
    case 0x58: return VK_FORMAT_R8G8_SINT;
    case 0x59: return VK_FORMAT_R16G16_UINT;
    case 0x5A: return VK_FORMAT_R16G16_SINT;
    case 0x5B: return VK_FORMAT_R32G32_UINT;
    case 0x5C: return VK_FORMAT_R32G32_SINT;
    case 0x5D: return VK_FORMAT_R8G8B8_UINT;
    case 0x5E: return VK_FORMAT_R8G8B8_SINT;
    case 0x5F: return VK_FORMAT_R16G16B16_UINT;
    case 0x60: return VK_FORMAT_R16G16B16_SINT;
    case 0x61: return VK_FORMAT_R32G32B32_UINT;
    case 0x62: return VK_FORMAT_R32G32B32_SINT;
    case 0x63: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x64: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x65: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x66: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x67: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x68: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x6B: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case 0x6C: return VK_FORMAT_A2B10G10R10_SINT_PACK32;
    default: {
        static uint8_t told[256];
        if (f != 0x2E && !told[f & 0xFF]++) LOG("[vk] vertex format %#x unknown: read as RGBA32F\n", f);
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
    }
}

// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
static VkFormat vertex_format_supported(VkFormat f) {
    static uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    if (!known[i]) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        known[i] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
    }
    if (known[i] == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

// ---- Accessibility > Outlines (actor_draws.c): every draw that writes the scene's depth also writes, in two bits of the
// stencil the game leaves alone, whether it is of an enemy, an item or neither. So a thing behind a wall loses its bits
// to the wall, whatever the order. Only dynamic state changes: no shader and no pipeline.
#define OUTLINE_SHIFT 6
#define OUTLINE_BITS (3u << OUTLINE_SHIFT)
static bool outlines_on(void) { return g_settings.outline_enemies || g_settings.outline_items; }

// Adds them to a draw's stencil state (op nibbles fail, zfail, pass, front then back). False: left as the game has it.
static bool outline_draw(uint32_t *ops, uint32_t *cmp, uint32_t wm[2], uint32_t ref[2], bool sten) {
    int k = st.nstream ? actor_draw_kind(st.vbuf[0].addr, (uint32_t)renderer_present_count()) : ACTOR_NONE;
    if ((k == ACTOR_ENEMY && !g_settings.outline_enemies) || (k == ACTOR_ITEM && !g_settings.outline_items)) k = ACTOR_NONE;
    if (!sten) *ops = 0x311311, *cmp = 0x88, wm[0] = wm[1] = 0, ref[0] = ref[1] = 0;  // (keep, keep, replace; always)
    for (int f = 0; f < 2; f++) {
        uint32_t o = *ops >> (12 * f), pass = o >> 8 & 0xF, zfail = o >> 4 & 0xF, fail = o & 0xF;
        if (pass != 3 && !(pass <= 1 && zfail <= 1 && fail <= 1)) return false;  // (it counts or clears: not touched)
    }
    for (int f = 0; f < 2; f++) {
        if ((*ops >> (12 * f + 8) & 0xF) != 3) *ops = (*ops & ~(0xF00u << 12 * f)) | 0x300u << 12 * f, wm[f] = 0;
        wm[f] |= OUTLINE_BITS;
        ref[f] = (ref[f] & ~OUTLINE_BITS) | (uint32_t)k << OUTLINE_SHIFT;
    }
    return true;
}

static VkStencilOp stencil_op(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

// The format a colour target is drawn in: its view's when the view sets one (BOTW draws its NPC speech bubbles into a
// BC4 texture through an RGBA16 UINT view of its blocks: the shader has to write integers)
static uint32_t rt_format(int i) {
    // Mali and Metal (MoltenVK) need the output type of the attachment as bound: a float target viewed as UINT is
    // written as uvec4 (Metal refuses the pipeline otherwise: "output of type float4 is not compatible with a
    // MTLPixelFormatRGBA16Uint color attachment"). Other GPUs: as before.
    if (!g_vk.is_mali && !g_vk.moltenvk) return st.rt.color[i]->format;
    return st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && st.rt.cview[i].format ? st.rt.cview[i].format : st.rt.color[i]->format;
}
// Integer colour formats (no blending on them: build_pipeline)
static bool vk_format_is_int(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_B8G8R8A8_UINT: case VK_FORMAT_B8G8R8A8_SINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_A2R10G10B10_UINT_PACK32: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16_SINT:
    case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32_SINT:
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: return true;
    default: return false;
    }
}
int rt_kind(uint32_t f) {
    int k;
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: k = 2; break;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: k = 1; break;
    default: return 0;
    }
    // 16 / 8-bit components: the shader writes the register's low bits (translate.c; Mali saturates wider values, other
    // GPUs keep the low bits themselves: as before there)
    if (!g_vk.is_mali) return k;
    switch (vk_format(f)) {
    case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16A16_UINT: return 5;
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8A8_UINT: return 6;
    case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16_SINT: case VK_FORMAT_R16G16B16A16_SINT: return 7;
    case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8A8_SINT: return 8;
    default: return k;
    }
}

// ================================================================== graphics pipelines
// Everything a pipeline bakes in, captured by value so it can be built on a worker thread: the program, and the
// fixed state (PipeState, also what the pipeline list stores; zeroed before it is filled: compared and hashed whole).
#define ZERO_BINDING 16
typedef struct {
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, poly_fill;
    uint32_t write_mask[8];
    uint8_t feedback;  // samples a color target it writes (VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT)
    uint8_t depth_clamp;  // nvnCommandBufferSetDepthClamp (in what was padding: older pipeline lists read it as off)
} PipeState;
typedef struct { Prog *prog; PipeState s; } PipeKey;

struct WarmPipe;
// state: 0 building, 1 ready, 2 failed. w: the stages and state it was built for, whose whole pipeline replaces pipe
// once there is one (pipe_whole); gen: pipe_gen when pipe was last taken from w.
typedef struct { PipeKey k; uint64_t hash; VkPipeline pipe; _Atomic int state; struct WarmPipe *w; uint32_t gen; bool whole; } Pipe;
#define PIPE_TAB 8192  // (the first size; grown at half load like prog_tab)
typedef struct { uint64_t key; Pipe *pipe; } PipeSlot;
static PipeSlot *pipe_tab;
static uint32_t pipe_cap, pipe_n;
static uint32_t pipe_slot_of(uint64_t h, uint32_t cap) { return (uint32_t)(h ^ (h >> 29)) & (cap - 1); }
static void pipe_tab_grow(void) {
    uint32_t cap = pipe_cap ? pipe_cap * 2 : PIPE_TAB;
    PipeSlot *nt = calloc(cap, sizeof *nt);
    if (!nt) { LOG("FATAL: pipeline table: out of memory (%u slots)\n", cap); abort(); }
    for (uint32_t i = 0; i < pipe_cap; i++) {
        if (!pipe_tab[i].key) continue;
        uint32_t s = pipe_slot_of(pipe_tab[i].key, cap);
        while (nt[s].key) s = (s + 1) & (cap - 1);
        nt[s] = pipe_tab[i];
    }
    if (pipe_cap) LOG("[vk] pipeline table: %u pipelines, %u -> %u slots\n", pipe_n, pipe_cap, cap);
    free(pipe_tab);
    pipe_tab = nt;
    pipe_cap = cap;
}
// What draw_ found for the previous draw (see prog_memo): its program (prog), valid while key_gen and the window's
// conventions are the same; its pipeline key's inputs (key) and the pipeline itself (pipe).
static struct {
    struct { uint64_t gen; uint32_t origin, dmode; NvnProgram *np; Prog *pr; bool points; } prog;
    struct { uint64_t gen; Prog *pr; uint8_t cls, fb; } key;
    Pipe *pipe[4];  // the last pipelines found, the latest first (each holds its key)
} dmemo;

// 8 bytes a step (PipeKey is ~700 bytes, hashed per draw); in-memory tables only - hmix values are compared with
// stored constants (fragment-shader hashes) and must not change.
uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// The driver's verdict on the pipeline cache for a pipeline just made (creation feedback): to the cache saver
// (device.c), and counted for the pre-warm's log.
static _Atomic int pso_cache_hits, pso_cache_misses, pso_cache_untold;  // (untold: made with no feedback asked for)
static _Atomic uint64_t pso_miss_ns;  // the driver's time for the misses, all threads together
static void cache_feedback(const VkPipelineCreationFeedback *fb) {
    bool hit = (fb->flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) &&
               (fb->flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT);
    atomic_fetch_add(hit ? &pso_cache_hits : &pso_cache_misses, 1);
    if (!hit && fb->flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) atomic_fetch_add(&pso_miss_ns, fb->duration);
    extern void vk_pipeline_cache_note(bool hit);
    vk_pipeline_cache_note(hit);
}

// The game shaders' specialization: GATHER_BIAS (translate.c glsl_gather), how far a gather's coordinates move to pick
// the texels Maxwell picks: 0 on NVIDIA, which rounds as Maxwell does, else 1 / 2^(subTexelPrecisionBits + 1) of a texel.
// SAVAGEWIND_VK_GATHER_BIAS=0: none, =1: that bias on NVIDIA too (A/B).
// The game's pipelines take flat outputs from the last vertex, as NVN, where the device can (device.c provoking_last)
static const void *vk_provoking_state(void) {
    static const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT,
        .provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT};
    return g_vk.provoking_last ? &pv : NULL;
}
static float gather_bias = -1;
static float vk_gather_bias(void) {
    if (gather_bias < 0) {
        const char *e = getenv("SAVAGEWIND_VK_GATHER_BIAS");
        bool on = e ? atoi(e) != 0 : g_vk.props.vendorID != 0x10DE;
        uint32_t bits = g_vk.props.limits.subTexelPrecisionBits;
        gather_bias = on ? 1.0f / (float)(1u << ((bits ? bits : 8) + 1)) : 0.0f;
        LOG("[vk] gather bias: %g of a texel (%u sub-texel bits%s)\n", gather_bias, bits, on ? "" : ", off");
    }
    return gather_bias;
}
static const VkSpecializationMapEntry gather_spec_entry = {GATHER_BIAS_ID, 0, 4};
static const VkSpecializationInfo *vk_gather_spec(void) {
    static VkSpecializationInfo si = {1, &gather_spec_entry, 4, &gather_bias};
    vk_gather_bias();
    return &si;
}

// MoltenVK converts a shader module's SPIR-V to MSL with one converter per module, unguarded: two pipeline workers
// building pipelines of the same module at once corrupted it (a crash in SPIRV-Cross's
// CompilerMSL::replace_illegal_entry_point_names, mid-game). Builds of the same module take turns there, by a lock per
// module (striped; both stages' locks in a fixed order); other modules still build in parallel. Elsewhere: no locks.
#define MVK_MODULE_LOCKS 64
static pthread_mutex_t mvk_module_locks[MVK_MODULE_LOCKS];
static pthread_once_t mvk_module_locks_once = PTHREAD_ONCE_INIT;
static void mvk_module_locks_init(void) {
    for (int i = 0; i < MVK_MODULE_LOCKS; i++) pthread_mutex_init(&mvk_module_locks[i], NULL);
}
static int mvk_module_stripe(VkShaderModule m) {
    uint64_t h = (uint64_t)(uintptr_t)m * 0x9E3779B97F4A7C15ull;
    return (int)(h >> 58);  // (64 stripes)
}
// Locks the stripes of modules a and b (either may be VK_NULL_HANDLE); returns a mask for mvk_modules_unlock
static uint64_t mvk_modules_lock(VkShaderModule a, VkShaderModule b) {
    if (!g_vk.moltenvk) return 0;
    pthread_once(&mvk_module_locks_once, mvk_module_locks_init);
    uint64_t mask = (a ? 1ull << mvk_module_stripe(a) : 0) | (b ? 1ull << mvk_module_stripe(b) : 0);
    for (int i = 0; i < MVK_MODULE_LOCKS; i++) if (mask >> i & 1) pthread_mutex_lock(&mvk_module_locks[i]);
    return mask;
}
static void mvk_modules_unlock(uint64_t mask) {
    for (int i = MVK_MODULE_LOCKS - 1; i >= 0; i--) if (mask >> i & 1) pthread_mutex_unlock(&mvk_module_locks[i]);
}

// ---- a driver that dies making a pipeline (pipe_left.h). What this thread is handing it, for the crash's log; in the
// pre-warm it is also written down, and left out of it from the next start on.
static __thread struct { uint64_t id[2]; const char *step; int only; bool warm; } pipe_at;  // (only: 1 its vertex shader, 2 its fragment shader)
static uint64_t pipe_left_key;
static char pipe_left_path[1024];
static PipeLeft *pipe_left;  // (read by the pre-warm's threads, changed while none runs)
static int npipe_left;

static bool pipe_left_write(const PipeLeft *l) {  // (plain open and write: also from the crash handler)
#ifndef O_BINARY
#define O_BINARY 0
#endif
    int fd = open(pipe_left_path, O_WRONLY | O_CREAT | O_APPEND | O_BINARY, 0644);
    if (fd < 0) return false;
    bool ok = write(fd, l, sizeof *l) == (int)sizeof *l;
    close(fd);
    return ok;
}

static void pipe_at_note(void) {  // (dispatch.c fatal_trace)
    if (!pipe_at.step) return;
    if (!pipe_at.id[0] && !pipe_at.id[1]) {  // (setup's compiles have a note of their own, precompile.c)
        fprintf(stderr, "in the driver, making a pipeline: %s\n", pipe_at.step);
        return;
    }
    fprintf(stderr, "in the driver, making a pipeline: %s (translations %016llx %016llx)%s\n", pipe_at.step,
            (unsigned long long)pipe_at.id[0], (unsigned long long)pipe_at.id[1], pipe_at.warm ? ", in the pre-warm" : "");
    if (!pipe_at.warm || !pipe_left_path[0]) return;
    PipeLeft l = {pipe_left_key, {pipe_at.only == 2 ? 0 : pipe_at.id[0], pipe_at.only == 1 ? 0 : pipe_at.id[1]}, PIPE_LEFT_CRASH, 0};
    if (!pipe_left_write(&l)) fprintf(stderr, "  (it could not be noted)\n");
}

static VkResult create_pipeline_in(const PipeState *k, VkShaderModule vsm, VkShaderModule fsm, VkPipelineLayout layout,
                                   VkPipelineCache cache, VkPipelineCreateFlags flags, VkPipeline *out);
static VkResult create_pipeline(const PipeState *k, VkShaderModule vsm, VkShaderModule fsm, VkPipelineLayout layout, VkPipeline *out) {
    return create_pipeline_in(k, vsm, fsm, layout, g_vk.pcache, 0, out);
}

static VkResult create_pipeline_in(const PipeState *k, VkShaderModule vsm, VkShaderModule fsm, VkPipelineLayout layout,
                                   VkPipelineCache cache, VkPipelineCreateFlags flags, VkPipeline *out) {
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vsm, .pName = "main",
         .pSpecializationInfo = vk_gather_spec()},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fsm, .pName = "main",
         .pSpecializationInfo = vk_gather_spec()}};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                          .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &dvi : NULL,
                                               .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = topo_class_base(k->topo_class)};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .pNext = vk_provoking_state(),
                                                 .depthClampEnable = k->depth_clamp && g_vk.depth_clamp,
                                                 .polygonMode = k->poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cba[i].colorWriteMask = k->write_mask[i];
        // (integer targets can't blend: the spec forbids it and other drivers ignore it; MoltenVK warns and Metal's
        // result is undefined)
        if (((k->blend_on >> i) & 1) && !(g_vk.moltenvk && vk_format_is_int(k->color[i]))) {
            const uint8_t *b = k->blend[i];
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(b[1]);
            cba[i].dstColorBlendFactor = blend_factor(b[2]);
            cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            cba[i].colorBlendOp = blend_op(b[5]);
            cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = k->ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                        .colorAttachmentCount = k->ncolor, .pColorAttachmentFormats = k->color,
                                        .depthAttachmentFormat = k->depth, .stencilAttachmentFormat = k->stencil};
    VkPipelineCreationFeedback fb = {0};
    VkPipelineCreationFeedbackCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
                                                .pPipelineCreationFeedback = &fb};
    // On AMD's Windows proprietary driver (e.g. RX 480 / Polaris), attaching VkPipelineCreationFeedbackCreateInfo
    // causes vkCreateGraphicsPipelines to crash inside amdvlk64.dll.
    void *pnext = &ri;
    if (!g_vk.amd_proprietary) {
        fci.pNext = &ri;
        pnext = &fci;
    }
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = pnext, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = layout,
                                       .flags = flags | (k->feedback ? VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT : 0)};
    *out = VK_NULL_HANDLE;
    uint64_t mlk = mvk_modules_lock(vsm, fsm);
    pipe_at.step = "made whole";
    VkResult r = vk_create_graphics_pipelines(cache, 1, &pi, out);
    pipe_at.step = NULL;
    mvk_modules_unlock(mlk);
    if (r == VK_PIPELINE_COMPILE_REQUIRED) {
        *out = VK_NULL_HANDLE;  // (a lookup: not in the cache)
    } else if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
    } else if (cache == g_vk.pcache) {
        if (g_vk.amd_proprietary) {  // (no feedback asked for: the cache saver takes every pipeline as new)
            extern void vk_pipeline_cache_note(bool hit);
            vk_pipeline_cache_note(false);
            atomic_fetch_add(&pso_cache_untold, 1);
        } else {
            cache_feedback(&fb);
        }
    }
    return r;
}

// ---- graphics pipeline libraries (VK_EXT_graphics_pipeline_library, g_vk.gpl). Each vertex shader and each fragment
// shader is compiled once into a library of its own, apart from the fixed state; a pipeline is linked from those two
// and two libraries of state only (vertex input; fragment output: targets, blending, write masks) - fast linking, no
// shader compile. A draw with other blending, targets or vertex layout then costs a link instead of most of a
// compile (4-50 ms when the driver has the shaders of another state; measured), and the precompilation (precompile.c)
// can compile every shader of the game into the pipeline cache without knowing the states it will be drawn with.
// Pipelines whose fragment shader reads a target it writes (feedback loops) are made whole, as before. The
// precompiled shaders' libraries are in a cache of their own (g_vk.pcache_pre, device.c), only read while playing:
// a shader's library is looked up there first, failing instead of compiling, then made into the pipeline cache.
// SAVAGEWIND_VK_NO_GPL=1: whole pipelines for all (device.c).
static const VkDynamicState DYN_VI[] = {VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
static const VkDynamicState DYN_PRE[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
                                         VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
                                         VK_DYNAMIC_STATE_LINE_WIDTH};
static const VkDynamicState DYN_FS[] = {VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
                                        VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                                        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
static const VkDynamicState DYN_OUT[] = {VK_DYNAMIC_STATE_BLEND_CONSTANTS};

// Looked up in the precompiled shaders' cache (gpl_stage_lib): how many were there and were not (#1803: a start whose
// pre-warm compiled ~5800 of them for 40 s, its precompiled shaders loaded, says nothing of which were missing), and how
// many of those found the driver says it took from somewhere else, a cache of its own: a file it loads but can't use
// looks fine for as long as that one has them all.
static _Atomic int pre_libs_found, pre_libs_missed, pre_libs_elsewhere;

static VkResult gpl_create(VkGraphicsPipelineCreateInfo *pi, VkGraphicsPipelineLibraryFlagsEXT what, VkPipelineCache cache,
                           VkPipeline *out) {
    VkGraphicsPipelineLibraryCreateInfoEXT li = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
                                                 .pNext = pi->pNext, .flags = what};
    VkPipelineCreationFeedback fb = {0};
    VkPipelineCreationFeedbackCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pNext = &li,
                                                .pPipelineCreationFeedback = &fb};
    pi->sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pi->pNext = &fci;
    pi->flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    *out = VK_NULL_HANDLE;
    const bool vs = what == VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
    const bool lookup = pi->flags & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    pipe_at.only = !pi->stageCount ? 0 : vs ? 1 : 2;
    pipe_at.step = !pi->stageCount ? "a library of its fixed state" : vs ? lookup ? "the vertex shader looked up" : "the vertex shader's library"
                                                                  : lookup ? "the fragment shader looked up" : "the fragment shader's library";
    VkResult r = vk_create_graphics_pipelines(cache, 1, pi, out);
    pipe_at.step = NULL, pipe_at.only = 0;
    if (r == VK_PIPELINE_COMPILE_REQUIRED) {
        *out = VK_NULL_HANDLE;  // (lookup only: not in that cache)
    } else if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline library %#x failed: %d\n", what, r);
    } else if (cache == g_vk.pcache) {
        cache_feedback(&fb);
    } else if (cache && cache == g_vk.pcache_pre) {
        extern void vk_precompiled_cache_note(bool hit);
        bool told = fb.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT;
        bool hit = told && (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT);
        vk_precompiled_cache_note(hit);
        if (told && !hit && (pi->flags & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT))
            atomic_fetch_add(&pre_libs_elsewhere, 1);
    }
    return r;
}

// The descriptor set layout of a stage's own set, and a pipeline layout of it alone (stage_build)
static void stage_layouts(StageBuild *b, int stage) {
    uint32_t set = stage == STAGE_VERTEX ? 0 : 1;
    ubo_dynamic_mark_stage(b->binds, b->nbinds, set);
    b->set_layout = vk_set_layout(b->binds, b->nbinds, set, stage == STAGE_VERTEX ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT);
    VkDescriptorSetLayout sl[2] = {stage == STAGE_VERTEX ? b->set_layout : VK_NULL_HANDLE, b->set_layout};
    VkPushConstantRange ranges[2];
    int nr = push_ranges(b->si->mvec | (b->si->rt_cap ? 2 : 0), b->si->hdr && stage == STAGE_FRAGMENT, ranges);
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT, .setLayoutCount = set + 1,
                                     .pSetLayouts = sl, .pushConstantRangeCount = (uint32_t)nr,
                                     .pPushConstantRanges = ranges};
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &b->lib_layout));
}

// A vertex shader's pre-rasterization library (depth clamp, polygon mode) or a fragment shader's library (samples,
// alpha to coverage), into cache; lookup: only if cache has it (no compile)
static VkPipeline gpl_shader_lib(VkShaderModule m, int stage, VkPipelineLayout layout, int variant, VkPipelineCache cache,
                                 bool lookup) {
    VkPipelineShaderStageCreateInfo st = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                          .stage = stage == STAGE_VERTEX ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT,
                                          .module = m, .pName = "main", .pSpecializationInfo = vk_gather_spec()};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.pNext = &ri, .stageCount = 1, .pStages = &st, .layout = layout,
                                       .flags = lookup ? VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT : 0};
    VkPipeline p;
    if (stage == STAGE_VERTEX) {
        VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .pNext = vk_provoking_state(),
                                                     .depthClampEnable = (variant & 1) && g_vk.depth_clamp,
                                                     .polygonMode = (variant & 2) ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE,
                                                     .lineWidth = 1};
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                               .dynamicStateCount = sizeof DYN_PRE / sizeof DYN_PRE[0], .pDynamicStates = DYN_PRE};
        pi.pViewportState = &vs;
        pi.pRasterizationState = &rs;
        pi.pDynamicState = &dy;
        return gpl_create(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, cache, &p) == VK_SUCCESS ? p : VK_NULL_HANDLE;
    }
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)(1u << (variant >> 1)),
                                               .alphaToCoverageEnable = variant & 1};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = sizeof DYN_FS / sizeof DYN_FS[0], .pDynamicStates = DYN_FS};
    pi.pDepthStencilState = &ds;
    pi.pMultisampleState = &ms;
    pi.pDynamicState = &dy;
    return gpl_create(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, cache, &p) == VK_SUCCESS ? p : VK_NULL_HANDLE;
}

static int samples_log2(uint32_t n) { int l = 0; while ((1u << l) < n && l < 6) l++; return l; }

// A stage's library for this state: made once (the first thread to make it keeps it)
static VkPipeline gpl_stage_lib(StageBuild *b, int stage, const PipeState *s) {
    int variant = stage == STAGE_VERTEX ? (s->depth_clamp ? 1 : 0) | (s->poly_fill ? 2 : 0)
                                        : (samples_log2(s->samples) << 1) | (s->a2c ? 1 : 0);
    if (variant >= 8 || !b->lib_layout) return VK_NULL_HANDLE;
    uint64_t have = atomic_load(&b->lib[variant]);
    if (have) return (VkPipeline)(uintptr_t)have;
    VkPipeline p = g_vk.pcache_pre ? gpl_shader_lib(b->m, stage, b->lib_layout, variant, g_vk.pcache_pre, true) : VK_NULL_HANDLE;
    if (g_vk.pcache_pre) atomic_fetch_add(p ? &pre_libs_found : &pre_libs_missed, 1);  // (the pre-warm's line)
    // (testing) SAVAGEWIND_LOG_LIBS=1: each shader library the precompiled shaders' cache did not have (precompile.c)
    static int log_libs = -1;
    if (log_libs < 0) log_libs = getenv("SAVAGEWIND_LOG_LIBS") != NULL;
    if (!p && log_libs && g_vk.pcache_pre)
        LOG("[vk] library not precompiled: %s variant %d, %u instructions%s%s%s\n", stage == STAGE_VERTEX ? "vertex" : "fragment",
            variant, b->si->num_insts, b->si->mvec ? ", motion vector" : "", b->si->mvec_still ? ", still" : "",
            b->si->mvec_mask ? ", reactive mask" : "");
    if (!p) p = gpl_shader_lib(b->m, stage, b->lib_layout, variant, g_vk.pcache, false);
    if (!p) return VK_NULL_HANDLE;
    uint64_t want = 0;
    if (!atomic_compare_exchange_strong(&b->lib[variant], &want, (uint64_t)(uintptr_t)p)) {  // (another thread made it)
        vk_destroy_pipeline(p);
        return (VkPipeline)(uintptr_t)want;
    }
    return p;
}

// The state-only libraries, by the part of the state each takes
typedef struct GplLib { PipeState key; VkPipeline lib; struct GplLib *next; } GplLib;
#define GPL_TAB 1024
static GplLib *gpl_tab[2][GPL_TAB];
static pthread_mutex_t gpl_lock = PTHREAD_MUTEX_INITIALIZER;

static VkPipeline gpl_state_lib(const PipeState *s, bool output) {
    PipeState k;
    memset(&k, 0, sizeof k);
    if (!output) {
        memcpy(k.attr_fmt, s->attr_fmt, sizeof k.attr_fmt);
        memcpy(k.attr_off, s->attr_off, sizeof k.attr_off);
        memcpy(k.attr_bind, s->attr_bind, sizeof k.attr_bind);
        k.attr_mask = s->attr_mask;
        memcpy(k.stride, s->stride, sizeof k.stride);
        memcpy(k.divisor, s->divisor, sizeof k.divisor);
        k.used_streams = s->used_streams;
        k.topo_class = s->topo_class;
    } else {
        memcpy(k.color, s->color, sizeof k.color);
        k.depth = s->depth;
        k.stencil = s->stencil;
        k.ncolor = s->ncolor;
        k.samples = s->samples;
        memcpy(k.blend, s->blend, sizeof k.blend);
        k.blend_on = s->blend_on;
        k.a2c = s->a2c;
        memcpy(k.write_mask, s->write_mask, sizeof k.write_mask);
    }
    uint64_t h = hash_words(output ? 0x5bd1e995u : 0x27d4eb2fu, &k, sizeof k);
    pthread_mutex_lock(&gpl_lock);
    GplLib *e = gpl_tab[output][h & (GPL_TAB - 1)];
    while (e && memcmp(&e->key, &k, sizeof k)) e = e->next;
    if (e) { pthread_mutex_unlock(&gpl_lock); return e->lib; }
    VkPipeline p = VK_NULL_HANDLE;
    VkGraphicsPipelineCreateInfo pi = {0};
    if (!output) {
        VkVertexInputAttributeDescription va[32];
        VkVertexInputBindingDescription vb[17];
        VkVertexInputBindingDivisorDescriptionEXT vd[17];
        uint32_t na = 0, nb = 0, nd = 0;
        for (int i = 0; i < 32; i++)
            if (k.attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k.attr_bind[i], k.attr_fmt[i], k.attr_off[i]};
        for (uint32_t st = 0; st < 17; st++) {
            if (!(k.used_streams & (1u << st))) continue;
            bool inst = k.divisor[st] != 0;
            vb[nb++] = (VkVertexInputBindingDescription){st, k.stride[st], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
            if (inst && k.divisor[st] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){st, k.divisor[st]};
        }
        VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                              .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                                   .pNext = nd ? &dvi : NULL, .vertexBindingDescriptionCount = nb,
                                                   .pVertexBindingDescriptions = vb, .vertexAttributeDescriptionCount = na,
                                                   .pVertexAttributeDescriptions = va};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = topo_class_base(k.topo_class)};
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                               .dynamicStateCount = sizeof DYN_VI / sizeof DYN_VI[0], .pDynamicStates = DYN_VI};
        pi.pVertexInputState = &vi;
        pi.pInputAssemblyState = &ia;
        pi.pDynamicState = &dy;
        gpl_create(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, VK_NULL_HANDLE, &p);
    } else {
        VkPipelineColorBlendAttachmentState cba[8] = {0};
        for (uint32_t i = 0; i < k.ncolor && i < 8; i++) {
            cba[i].colorWriteMask = k.write_mask[i];
            if (((k.blend_on >> i) & 1) && !(g_vk.moltenvk && vk_format_is_int(k.color[i]))) {  // (MoltenVK: integer targets can't blend)
                const uint8_t *b = k.blend[i];
                cba[i].blendEnable = VK_TRUE;
                cba[i].srcColorBlendFactor = blend_factor(b[1]);
                cba[i].dstColorBlendFactor = blend_factor(b[2]);
                cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
                cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
                cba[i].colorBlendOp = blend_op(b[5]);
                cba[i].alphaBlendOp = blend_op(b[6]);
            }
        }
        VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                  .attachmentCount = k.ncolor, .pAttachments = cba};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = (VkSampleCountFlagBits)k.samples, .alphaToCoverageEnable = k.a2c};
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                               .dynamicStateCount = sizeof DYN_OUT / sizeof DYN_OUT[0], .pDynamicStates = DYN_OUT};
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k.ncolor,
                                            .pColorAttachmentFormats = k.color, .depthAttachmentFormat = k.depth,
                                            .stencilAttachmentFormat = k.stencil};
        pi.pNext = &ri;
        pi.pColorBlendState = &cb;
        pi.pMultisampleState = &ms;
        pi.pDynamicState = &dy;
        gpl_create(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, VK_NULL_HANDLE, &p);
    }
    if (p) {
        e = calloc(1, sizeof *e);
        e->key = k;
        e->lib = p;
        e->next = gpl_tab[output][h & (GPL_TAB - 1)];
        gpl_tab[output][h & (GPL_TAB - 1)] = e;
    }
    pthread_mutex_unlock(&gpl_lock);
    return p;
}

// A graphics pipeline: linked from libraries (g_vk.gpl), else whole. *linked: it is a fast link of libraries.
static VkResult make_graphics(const PipeState *s, StageBuild *v, StageBuild *f, VkShaderModule vsm, VkShaderModule fsm,
                              VkPipelineLayout layout, VkPipeline *out, bool *linked) {
    *linked = false;
    if (g_vk.gpl && v && f && !s->feedback) {
        VkPipeline libs[4] = {gpl_state_lib(s, false), gpl_stage_lib(v, STAGE_VERTEX, s), gpl_stage_lib(f, STAGE_FRAGMENT, s),
                              gpl_state_lib(s, true)};
        if (libs[0] && libs[1] && libs[2] && libs[3]) {
            VkPipelineLibraryCreateInfoKHR li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .libraryCount = 4,
                                                 .pLibraries = libs};
            VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li, .layout = layout};
            *out = VK_NULL_HANDLE;
            pipe_at.step = "linked from its libraries";
            VkResult r = vk_create_graphics_pipelines(VK_NULL_HANDLE, 1, &pi, out);
            pipe_at.step = NULL;
            if (r == VK_SUCCESS) { *linked = true; return r; }
            static int n;
            if (n++ < 10) LOG("[vk] pipeline link failed: %d (made whole)\n", r);
        }
    }
    return create_pipeline(s, vsm, fsm, layout, out);
}

// Graphics pipelines by stages and fixed state, whoever made them first: a draw (build_pipeline, for its Prog's
// Pipe) or the pre-warm. One being built is waited for; the pre-warm skips those a draw made first.
typedef struct WarmPipe {
    const ShaderInfo *vi, *fi;
    PipeState s;
    uint64_t hash;
    VkPipeline pipe;
    _Atomic int state;  // 1 being built, 2 ready, 3 failed
    struct WarmPipe *next;
    VkPipeline whole;   // (pipe_whole) the whole pipeline of a fast-linked one, once there is one (__atomic)
    VkShaderModule vsm, fsm;  // what it is built from (stage and program builds are never freed)
    VkPipelineLayout layout;
    int can_whole, queued;    // (__atomic) the above are set; queued for the upgrade thread
    struct WarmPipe *up_next;  // in the upgrade queue
} WarmPipe;
#define WARM_TAB 16384
static WarmPipe *warm_tab[WARM_TAB];
static pthread_mutex_t warm_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t warm_cond = PTHREAD_COND_INITIALIZER;

// ---- whole pipelines for fast-linked ones (opt pipe_whole). A pipeline linked from libraries (above) costs no
// compile, but RADV compiles each stage's library without the other stage and without the vertex layout or the
// targets: the vertex shader fetches its attributes through a prolog chosen at draw time, the fragment shader exports
// through an epilog, nothing is optimized across the stages, and binding one costs the driver more. Measured on the
// Steam Deck (whole pipelines for all, SAVAGEWIND_VK_NO_GPL=1, against the libraries, two starts each, native,
// uncapped): GPU work -5% a frame at Hyrule Castle and -6.5% at Kakariko, the recorder thread -13% cycles a draw,
// frame rate +1.7% and +5.2%. So a fast-linked pipeline is what a draw uses until its whole pipeline is there: its
// first draw queues it for one thread of low priority (plat_thread_background), which takes it from the driver's caches
// if they have it (a file read) and compiles it otherwise, using at most a fifth of a core (SAVAGEWIND_PIPE_WHOLE_PACE),
// so no frame waits for it. Then every Pipe of those stages and state takes it at its next draw (pipe_gen). Only pipelines that
// are drawn with are queued (the pre-warm links thousands a session never draws). A fast-linked pipeline is never
// destroyed (a command buffer in flight or the bind memo may still hold it; RADV's are small).
static WarmPipe *up_head, *up_tail;
static pthread_mutex_t up_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t up_cond = PTHREAD_COND_INITIALIZER;
static _Atomic uint32_t pipe_gen = 1;  // bumped by every whole pipeline that replaces a fast-linked one

// (SAVAGEWIND_VK_SHADER_STATS=2) the driver's own listings of a fragment shader's code as well (RADV: its NIR, the ACO
// IR and the assembly), once per shader, into build/isa/<address>_<hash>_fs.txt beside the GLSL SAVAGEWIND_SAVE_MSL
// saves: where a compiled shader's instructions go.
static bool shader_stats_isa(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("SAVAGEWIND_VK_SHADER_STATS"); on = e && atoi(e) >= 2; }
    return on;
}
static VkPipelineCreateFlags shader_stats_flags(void) {
    if (!g_vk.shader_stats) return 0;
    return VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR | (shader_stats_isa() ? VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR : 0);
}
static void shader_isa_save(VkPipeline p, uint32_t exe, const char *fs) {
    static PFN_vkGetPipelineExecutableInternalRepresentationsKHR ir_fn;
    if (!ir_fn) ir_fn = (PFN_vkGetPipelineExecutableInternalRepresentationsKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetPipelineExecutableInternalRepresentationsKHR");
    if (!ir_fn || fs[0] == '?') return;
    char path[256];
    mkdir("build", 0755);
    mkdir("build/isa", 0755);
    snprintf(path, sizeof path, "build/isa/%s_fs.txt", fs);
    if (!access(path, F_OK)) return;
    VkPipelineExecutableInfoKHR ei = {.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = p, .executableIndex = exe};
    VkPipelineExecutableInternalRepresentationKHR ir[8];
    uint32_t n = 8;
    for (uint32_t i = 0; i < 8; i++) ir[i] = (VkPipelineExecutableInternalRepresentationKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INTERNAL_REPRESENTATION_KHR};
    if (ir_fn(g_vk.dev, &ei, &n, ir) < 0 || !n) return;
    for (uint32_t i = 0; i < n; i++) ir[i].pData = malloc(ir[i].dataSize ? ir[i].dataSize : 1);
    if (ir_fn(g_vk.dev, &ei, &n, ir) >= 0) {
        FILE *f = fopen(path, "w");
        for (uint32_t i = 0; f && i < n; i++)
            if (ir[i].isText && ir[i].pData) fprintf(f, "==== %s ====\n%.*s\n", ir[i].name, (int)ir[i].dataSize, (const char *)ir[i].pData);
        if (f) fclose(f);
    }
    for (uint32_t i = 0; i < 8; i++) free(ir[i].pData);
}

// (SAVAGEWIND_VK_SHADER_STATS) one line per stage of the pipeline: what the driver reports about the code it compiled
// (RADV: instructions, registers, spills, waves a SIMD can hold, ...), "[shstat] <vs or fs> <address>_<hash>: ...".
static void shader_stats_log(VkPipeline p, const WarmPipe *w) {
    static PFN_vkGetPipelineExecutablePropertiesKHR props_fn;
    static PFN_vkGetPipelineExecutableStatisticsKHR stats_fn;
    if (!props_fn) {
        props_fn = (PFN_vkGetPipelineExecutablePropertiesKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetPipelineExecutablePropertiesKHR");
        stats_fn = (PFN_vkGetPipelineExecutableStatisticsKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetPipelineExecutableStatisticsKHR");
        if (!props_fn || !stats_fn) return;
    }
    VkPipelineInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = p};
    VkPipelineExecutablePropertiesKHR ex[4];
    uint32_t n = 4;
    for (uint32_t i = 0; i < 4; i++) ex[i] = (VkPipelineExecutablePropertiesKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR};
    if (props_fn(g_vk.dev, &pi, &n, ex) < 0) return;
    char vs[48], fs[48];
    si_name(w->vi, vs, sizeof vs);
    si_name(w->fi, fs, sizeof fs);
    for (uint32_t e = 0; e < n; e++) {
        VkPipelineExecutableInfoKHR ei = {.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, .pipeline = p, .executableIndex = e};
        VkPipelineExecutableStatisticKHR st[40];
        uint32_t ns = 40;
        for (uint32_t i = 0; i < 40; i++) st[i] = (VkPipelineExecutableStatisticKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR};
        if (stats_fn(g_vk.dev, &ei, &ns, st) < 0) continue;
        bool frag = (ex[e].stages & VK_SHADER_STAGE_FRAGMENT_BIT) != 0;
        if (frag && shader_stats_isa()) shader_isa_save(p, e, fs);
        char line[1400];
        int l = snprintf(line, sizeof line, "[shstat] %s %s (vs %s, fs %s, maxwell %u+%u insts):", frag ? "fs" : "vs",
                         frag ? fs : vs, vs, fs, w->vi ? w->vi->num_insts : 0, w->fi ? w->fi->num_insts : 0);
        for (uint32_t i = 0; i < ns && l < (int)sizeof line - 64; i++) {
            const VkPipelineExecutableStatisticKHR *x = &st[i];
            switch (x->format) {
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR: l += snprintf(line + l, sizeof line - l, " %s=%u;", x->name, x->value.b32); break;
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR: l += snprintf(line + l, sizeof line - l, " %s=%lld;", x->name, (long long)x->value.i64); break;
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR: l += snprintf(line + l, sizeof line - l, " %s=%llu;", x->name, (unsigned long long)x->value.u64); break;
            default: l += snprintf(line + l, sizeof line - l, " %s=%.1f;", x->name, x->value.f64); break;
            }
        }
        LOG("%s\n", line);
    }
}

// (SAVAGEWIND_VK_SHADER_STATS) a pipeline built whole at once (not fast-linked, so never upgraded): the same again
// with the statistics captured, logged and thrown away
static void shader_stats_extra(const PipeState *s, VkShaderModule vsm, VkShaderModule fsm, VkPipelineLayout layout, const WarmPipe *w) {
    VkPipeline p;
    if (create_pipeline_in(s, vsm, fsm, layout, VK_NULL_HANDLE, shader_stats_flags(), &p) != VK_SUCCESS) return;
    shader_stats_log(p, w);
    vkDestroyPipeline(g_vk.dev, p, NULL);
}

static void *pipe_upgrader(void *a) {
    (void)a;
    prof_thread_name("pipe-upgrade");
    plat_thread_background();
    for (;;) {
        pthread_mutex_lock(&up_lock);
        while (!up_head) pthread_cond_wait(&up_cond, &up_lock);
        WarmPipe *w = up_head;
        up_head = w->up_next;
        if (!up_head) up_tail = NULL;
        pthread_mutex_unlock(&up_lock);
        VkPipeline p;
        uint64_t t0 = SDL_GetTicksNS();
        VkResult r = create_pipeline_in(&w->s, w->vsm, w->fsm, w->layout, g_vk.pcache,
                                        shader_stats_flags(), &p);
        uint64_t dt = SDL_GetTicksNS() - t0;
        if (r == VK_SUCCESS && g_vk.shader_stats) shader_stats_log(p, w);
        if (r == VK_SUCCESS) {
            __atomic_store_n(&w->whole, p, __ATOMIC_RELEASE);
            atomic_fetch_add(&pipe_gen, 1);
            atomic_fetch_add(dt < 2000000 ? &stat_whole_hit : &stat_whole_built, 1);
        } else {
            atomic_fetch_add(&stat_whole_failed, 1);
        }
        // A compile (not a cache hit) is followed by a pause of PIPE_WHOLE_PACE times its length: the thread takes at
        // most 1 / (1 + pace) of a core (a fifth by default) however many pipelines a new area brings.
        static int pace = -1;
        if (pace < 0) pace = getenv("SAVAGEWIND_PIPE_WHOLE_PACE") ? atoi(getenv("SAVAGEWIND_PIPE_WHOLE_PACE")) : 4;
        if (dt >= 2000000 && pace > 0) SDL_DelayNS(dt * (uint64_t)pace);
    }
    return NULL;
}

// w was built by a fast link: what its whole pipeline is built from (queued at its first draw, whole_queue)
static void whole_for(WarmPipe *w, VkShaderModule vsm, VkShaderModule fsm, VkPipelineLayout layout) {
    if (!vsm || !fsm || !layout) return;
    w->vsm = vsm, w->fsm = fsm, w->layout = layout;
    __atomic_store_n(&w->can_whole, 1, __ATOMIC_RELEASE);
}

static bool upgrader_ready;
static void start_upgrader(void) { upgrader_ready = start_shader_threads(pipe_upgrader, 1, "pipeline upgrade"); }

static void whole_queue(WarmPipe *w) {
    if (!__atomic_load_n(&w->can_whole, __ATOMIC_ACQUIRE) || __atomic_load_n(&w->queued, __ATOMIC_RELAXED)) return;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start_upgrader);
    // Optional: keep drawing with the fast link if the upgrade thread could not start.
    if (!upgrader_ready || __atomic_exchange_n(&w->queued, 1, __ATOMIC_ACQ_REL)) return;
    pthread_mutex_lock(&up_lock);
    w->up_next = NULL;
    if (up_tail) up_tail->up_next = w; else up_head = w;
    up_tail = w;
    pthread_cond_signal(&up_cond);
    pthread_mutex_unlock(&up_lock);
    atomic_fetch_add(&stat_whole_queued, 1);
}

// The pipeline a Pipe's draws bind: the whole one once there is one (and pipe_whole is on), else the one built first.
// Looked at again when pipe_gen moves or the switch flips, except by a Pipe that has its whole one already.
static inline VkPipeline pipe_current(Pipe *pp) {
    uint32_t g = atomic_load_explicit(&pipe_gen, memory_order_acquire) * 2 + (OPT_ON(PIPE_WHOLE) ? 1 : 0);
    if (__builtin_expect(pp->gen != g, 0)) {
        bool same_opt = ((pp->gen ^ g) & 1) == 0;
        pp->gen = g;
        if (pp->w && !(pp->whole && same_opt)) {
            VkPipeline whole = (g & 1) ? __atomic_load_n(&pp->w->whole, __ATOMIC_ACQUIRE) : VK_NULL_HANDLE;
            pp->whole = whole != VK_NULL_HANDLE;
            pp->pipe = whole ? whole : pp->w->pipe;
            if ((g & 1) && !whole) whole_queue(pp->w);
        }
    }
    return pp->pipe;
}

// true: made here, state 1 (the caller builds it, then warm_done); false: there already, and built.
static bool warm_get(const ShaderInfo *vi, const ShaderInfo *fi, const PipeState *s, WarmPipe **out) {
    uint64_t h = hash_words((uint64_t)pair_slot(vi, fi) * 0x9E3779B97F4A7C15ull, s, sizeof *s);
    pthread_mutex_lock(&warm_lock);
    WarmPipe *w = warm_tab[h & (WARM_TAB - 1)];
    while (w && !(w->hash == h && w->vi == vi && w->fi == fi && !memcmp(&w->s, s, sizeof *s))) w = w->next;
    if (!w) {
        w = calloc(1, sizeof *w);
        w->vi = vi;
        w->fi = fi;
        w->s = *s;
        w->hash = h;
        w->state = 1;
        w->next = warm_tab[h & (WARM_TAB - 1)];
        warm_tab[h & (WARM_TAB - 1)] = w;
        pthread_mutex_unlock(&warm_lock);
        *out = w;
        return true;
    }
    while (atomic_load(&w->state) == 1) pthread_cond_wait(&warm_cond, &warm_lock);
    pthread_mutex_unlock(&warm_lock);
    *out = w;
    return false;
}

// The built entry with these stages and state, if there is one (asynchronous shaders: no job, no skipped draw).
static WarmPipe *warm_ready(const ShaderInfo *vi, const ShaderInfo *fi, const PipeState *s) {
    uint64_t h = hash_words((uint64_t)pair_slot(vi, fi) * 0x9E3779B97F4A7C15ull, s, sizeof *s);
    pthread_mutex_lock(&warm_lock);
    WarmPipe *w = warm_tab[h & (WARM_TAB - 1)];
    while (w && !(w->hash == h && w->vi == vi && w->fi == fi && !memcmp(&w->s, s, sizeof *s))) w = w->next;
    if (w && !(atomic_load(&w->state) == 2 && w->pipe)) w = NULL;
    pthread_mutex_unlock(&warm_lock);
    return w;
}

static void warm_done(WarmPipe *w, VkPipeline p, VkResult r) {
    pthread_mutex_lock(&warm_lock);
    w->pipe = p;
    atomic_store(&w->state, r == VK_SUCCESS ? 2 : 3);
    pthread_cond_broadcast(&warm_cond);
    pthread_mutex_unlock(&warm_lock);
}

static bool pso_record(int kind, uint64_t id0, uint64_t id1, const void *state, size_t n);

static void build_pipeline(void *arg) {
    Pipe *pp = arg;
    uint64_t pt0 = SDL_GetTicksNS();
    SW_ZONE("compile pipeline");
    PipeKey *k = &pp->k;
    WarmPipe *w;
    if (warm_get(k->prog->vi, k->prog->fi, &k->s, &w)) {
        VkPipeline p;
        bool linked;
        pipe_at.id[0] = vk_translate_id(k->prog->vi), pipe_at.id[1] = vk_translate_id(k->prog->fi);
        VkResult r = make_graphics(&k->s, k->prog->stages.v, k->prog->stages.f, k->prog->vs, k->prog->fs, k->prog->layout, &p, &linked);
        if (r == VK_SUCCESS && linked) whole_for(w, k->prog->vs, k->prog->fs, k->prog->layout);
        if (r == VK_SUCCESS && !linked && g_vk.shader_stats) shader_stats_extra(&k->s, k->prog->vs, k->prog->fs, k->prog->layout, w);
        warm_done(w, p, r);
        if (r == VK_SUCCESS) pso_record(1, pipe_at.id[0], pipe_at.id[1], &k->s, sizeof k->s);
        pipe_at.id[0] = pipe_at.id[1] = 0;
        atomic_fetch_add(&stat_compiles, 1);
        atomic_fetch_add(&prof_c_pipe, SDL_GetTicksNS() - pt0); atomic_fetch_add(&prof_c_npipe, 1);
        perfcount_add(PC_BUILDS, 1); perfcount_add(PC_BUILD_NS, SDL_GetTicksNS() - pt0);
    } else {
        atomic_fetch_add(&stat_warm, 1);
    }
    pp->w = w;
    pp->gen = 0;  // (pipe_current takes the whole pipeline at the first draw if there is one)
    pp->pipe = w->pipe;
    atomic_store(&pp->state, atomic_load(&w->state) == 2 ? 1 : 2);
}

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static uint64_t g_cur_fs_hash;
const char *snap_reason = "?";
// A snapshot of texture object t, or of its image through another object (BOTW reaches some targets through more than
// one), is stale once t is written. SAVAGEWIND_VK_SNAP_BY_OBJECT=1: by object only, as before.
static uint64_t snap_pass_now(void);
void snapshots_invalidate(NvnTexture *t) {
    if (!fbk.snap_mask) return;
    static int by_obj = -1;
    if (by_obj < 0) by_obj = getenv("SAVAGEWIND_VK_SNAP_BY_OBJECT") ? atoi(getenv("SAVAGEWIND_VK_SNAP_BY_OBJECT")) != 0 : !g_vk.is_mali;
    TexBackend *be = t && !by_obj ? (TexBackend *)t->backend : NULL;
    for (uint32_t m = fbk.snap_mask; m; m &= m - 1) {
        int i = __builtin_ctz(m);
        if (!(!t || fbk.snap_tex[i] == t || (be && fbk.snap_be[i] == be))) continue;
        if (t) fbk.snap_wpass[i] = snap_pass_now();
        if (fbk.snap_ok[i]) { fbk.snap_ok[i] = false; fbk.snap_why[i] = snap_reason; }
    }
}
static uint64_t snap_pass_now(void) { return ps.open && !st.rt_dirty ? ps.serial : ps.serial + 1; }  // (the pass a write now is in)
static void snapshots_invalidate_clear(NvnTexture *t) {  // (clear(), defined before this)
    TexBackend *be = t ? (TexBackend *)t->backend : NULL;
    for (int i = 0; i < 8; i++)
        if (t && (fbk.snap_tex[i] == t || (be && fbk.snap_be[i] == be))) fbk.snap_cleared[i] = true;
    snap_reason = "clear";
    snapshots_invalidate(t);
}

// (also Video > Scene copies: the row is shown where this is on)
bool vk_feedback_once(void) {
    const char *e = getenv("SAVAGEWIND_VK_FEEDBACK_ONCE");
    return e ? atoi(e) != 0 : !g_vk.feedback_loop;
}

typedef struct { NvnTexture *key; TexBackend copy; } Snap;
static Snap snaps[16];
static int nsnaps;

static inline const NvnTexEntry *bound_texture_entry(uint64_t handle) {
    if (!handle || !st.tpool) return NULL;
    uint32_t tic = handle & 0xFFFFF;
    if (tic < (uint32_t)st.tpool->count) return &((NvnTexEntry *)st.tpool->entries)[tic];
    return nvn_save_preview_entry(tic);
}

static const NvnTexEntry *shader_texture_entry(int stage, ShaderTexture *st_) {
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    return bound_texture_entry(slot >= 0 && slot < 32 ? st.tex[stage][slot] : 0);
}

static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_) {
    const NvnTexEntry *entry = shader_texture_entry(stage, st_);
    return entry ? entry->tex : NULL;
}

// (opt cascade_clear_all) a draw in a pass of the chain. One that samples the image (any texture object of its storage)
// while a layer has not had its own clear yet ends the chain: that layer's old contents might be what it reads. So does
// one into a layer cleared early before its own clear: its depth test reads the old contents (what it writes, its
// samples passed). Into a layer not cleared yet in the chain, the chain is not the plain pattern (dirty).
static void cca_draw(const ShaderInfo *vi, const ShaderInfo *fi) {
    if (!cca_sync() || cca.layer < 0) return;
    if (cca.seen != cca.all) {
        if (st.program && (st.program->stage_mask & (4 | 8 | 16))) {  // (stages whose textures are not looked at here)
            cca_end("a draw with geometry or tessellation stages");
            return;
        }
        const ShaderInfo *infos[2] = {vi, fi};
        for (int sg = 0; sg < 2; sg++)
            for (int i = 0; infos[sg] && i < infos[sg]->ntex; i++) {
                NvnTexture *t = shader_texture_object(sg, (ShaderTexture *)&infos[sg]->tex[i]);
                if (!t) continue;
                bool in = t->backend == cca.b || (t->addr && cca.addr && t->addr < cca.end &&
                                                  t->addr + tegra_total_size(&t->layout) > cca.addr);
                if (in) {
                    cca_end("a draw samples the image");
                    return;
                }
            }
    }
    uint32_t bit = 1u << cca.layer;
    if (!(cca.seen & bit)) {
        if (cca.spec & bit) {
            cca_end("a draw into a layer cleared early, before its own clear");
            return;
        }
        cca.dirty = true;
    }
    cca.pending &= ~bit;
    cca.touched |= bit;
}

// (vk_shadow_direct, textures.c) the cascades the game last made its half-size shadow copy from in this frame: its pass
// draws into the copy and samples them, a depth 2D array of 3 layers twice the copy's size. The copy's readers compare
// against them instead, at the same normalized coordinates and layers. Matched by storage address: the render target
// and a pool entry can be different host objects for one image.
static struct { uint64_t copy_addr; NvnTexture *src; uint64_t frame; } shadow_src;

static void shadow_copy_note(ShaderInfo *fi) {
    NvnTexture *copy = st.rt.ncolor > 0 ? st.rt.color[0] : NULL;
    if (vk_is_shadow_copy(copy) && copy->backend && depth_twin_format(copy->backend)) {
        ps.twin = copy->backend;
        pass_twin_tex = copy;
        if (st.rt.has_cview[0] && (st.rt.cview[0].setmask & 2)) {  // (a view of some layers)
            uint32_t l0 = st.rt.cview[0].min_layer, n = st.rt.cview[0].num_layers ? st.rt.cview[0].num_layers : 1;
            pass_twin_mask |= l0 >= 32 || n >= 32 ? ~0u : ((1u << n) - 1) << l0;
        } else pass_twin_mask = ~0u;
    }
    if (!vk_shadow_direct() || !vk_is_shadow_copy(copy) || !copy->addr) return;
    for (int i = 0; i < fi->ntex; i++) {
        NvnTexture *t = shader_texture_object(1, &fi->tex[i]);
        if (t && t->target == 4 && t->depth == 3 && renderer_format_is_depth(t->format) && t->width == 2 * copy->width &&
            t->height == 2 * copy->height) {
            if (!vk_shadow_scaled(t)) return;  // (Console: the copy, as the game made it)
            extern uint64_t vk_frame_counter(void);
            if (shadow_src.src != t || shadow_src.copy_addr != copy->addr) {
                static int nlog;
                if (nlog++ < 4) LOG("[shadow] the %ux%ux3 copy's readers compare against its %ux%ux3 cascades\n", copy->width,
                                    copy->height, t->width, t->height);
            }
            shadow_src.copy_addr = copy->addr, shadow_src.src = t, shadow_src.frame = vk_frame_counter();
            return;
        }
    }
}

// The cascades to compare against in place of t, if t is that copy and this frame's pass named them; else NULL (the
// copy, at the game's size)
static NvnTexture *shadow_copy_source(const NvnTexture *t) {
    extern uint64_t vk_frame_counter(void);
    return vk_shadow_direct() && t && shadow_src.src && shadow_src.frame == vk_frame_counter() &&
                   t->addr == shadow_src.copy_addr && vk_is_shadow_copy(t)
               ? shadow_src.src
               : NULL;
}

static TexBackend *snapshot_image(NvnTexture *t, TexBackend *src) {
    Snap *s = NULL;
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) s = &snaps[i];
    if (!s) {
        if (nsnaps == 16) { static int rr; s = &snaps[rr++ & 15]; } else s = &snaps[nsnaps++];
        s->key = t;
    }
    TexBackend *d = &s->copy;
    if (d->image && (d->width != src->width || d->height != src->height || d->format != src->format)) {
        vk_views_forget(d);  // (resolution change)
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = src->format; d->width = src->width; d->height = src->height; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || b->format != VK_FORMAT_D32_SFLOAT_S8_UINT) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    rec_CmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_readback_sync();
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// (debugging) SAVAGEWIND_FEEDBACK_DUMP=<frame>: the color targets that draws of that frame sampled while writing them,
// raw (level 0, layer 0), once the targets change after them: build/fbdump_<n>_<w>x<h>_f<vkformat>.bin. Compares
// the copies with the feedback loop pixel for pixel.
static NvnTexture *fbrun_tex[4];
static int nfbrun;
static bool fbdump_on(void) {
    static long at = -2;
    if (at == -2) at = getenv("SAVAGEWIND_FEEDBACK_DUMP") ? atol(getenv("SAVAGEWIND_FEEDBACK_DUMP")) : -1;
    return at >= 0 && renderer_present_count() == (uint64_t)at;
}
static void fbdump_note(NvnTexture *t) {
    if (!fbdump_on()) return;
    for (int i = 0; i < nfbrun; i++) if (fbrun_tex[i] == t) return;
    if (nfbrun < 4) fbrun_tex[nfbrun++] = t;
}
static void fbdump_flush(void) {
    static int n;
    for (int i = 0; i < nfbrun; i++) {
        TexBackend *b = fbrun_tex[i]->backend;
        if (!b || !b->image || b->aspect != VK_IMAGE_ASPECT_COLOR_BIT) continue;
        uint32_t bpp = b->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
        VkSpan out = vk_readback((uint64_t)b->width * b->height * bpp);
        vk_end_pass();
        st.rt_dirty = true;
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                               .imageExtent = {b->width, b->height, 1}};
        rec_CmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
        renderer_flush();
        vk_readback_sync();
        char path[160];
        snprintf(path, sizeof path, "build/fbdump_%d_%ux%u_f%d.bin", n++, b->width, b->height, b->format);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(out.ptr, 1, (size_t)b->width * b->height * bpp, f); fclose(f); }
        LOG("[feedback] dumped %s\n", path);
    }
    nfbrun = 0;
}

// #385: repeated G-buffer slots can alias one image, but only the first slot writes it.
// Selecting the last (masked-off) alias incorrectly takes the read-only path and skips feedback barriers.
// On by default since 0.5.1 (#614 ROG Ally, #684 Steam Machine): SAVAGEWIND_VK_FEEDBACK_ALIAS_FIX=0 brings back the
// last slot.
static int feedback_color_slot(Prog *pr, NvnTexture *t) {
    int last = -1, writable = -1;
    for (int k = 0; k < st.rt.ncolor; k++) {
        if (!feedback_same_image(st.rt.color[k], t)) continue;
        last = k;
        if (feedback_draw_writes_color(pr->fi->out_mask, st.channel_mask, k)) writable = k;
    }
    static int fix = -1;
    if (fix < 0) fix = !getenv("SAVAGEWIND_VK_FEEDBACK_ALIAS_FIX") || atoi(getenv("SAVAGEWIND_VK_FEEDBACK_ALIAS_FIX")) != 0;
    if (fix && writable >= 0) {
        static int nlog;
        if (last != writable && nlog++ < 8)
            LOG("[feedback-alias] slot %d aliases writable slot %d: feedback path selected\n", last, writable);
        return writable;
    }
    return last;
}

// The draw writes neither depth nor stencil: its depth attachment is only read.
static bool depth_read_only(void) {
    if (st.ds[0] && st.ds[1]) return false;
    if (!st.ds[3]) return true;
    uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
    for (int f = 0; f < 2; f++) {
        uint32_t o = f ? ops >> 12 : ops;
        if (!(st.stencil_mask[f] & 0xFF)) continue;
        for (int k = 0; k < 3; k++) {
            uint32_t v = (o >> (4 * k)) & 0xF;
            if (v >= 2 && v <= 8) return false;  // (stencil_op: 2..8 write, KEEP otherwise)
        }
    }
    return true;
}

static long logfb = -1, fbskip;  // (SAVAGEWIND_LOG_FEEDBACK)
static unsigned fb_draws;
// (opt fb_barrier 3, fb_or_state above)
static uint64_t fb_or_key(int ci) {  // (1 | K << 8 for the terrain's read of target 0, else 2)
    if (ci != 0 || g_cur_fs_hash != UINT64_C(0x50fc37edcd79cf02)) return 2;
    const Range u = st.ubuf[1][3];  // (c6: bindings count from c3)
    if (!u.addr || u.size < 0x20c) return 2;
    uint32_t k;
    memcpy(&k, (const uint8_t *)(uintptr_t)u.addr + 0x208, 4);
    return 1 | (uint64_t)k << 8;
}
static void resolve_feedback(Prog *pr) {
    fbk.n = 0;
    fbk.draw = false;
    fbt_need = 0;
    fb_or_draw = 0;
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_NO_FEEDBACK") != NULL;
    if (off) return;
    static struct { const ShaderInfo *vi, *fi; const void *tpool; uint64_t rt_gen, tgen0, tgen1; } rf_clean;
    if (rf_clean.vi == pr->vi && rf_clean.fi == pr->fi && rf_clean.tpool == st.tpool &&
        rf_clean.rt_gen == rt_gen && rf_clean.tgen0 == tex_gen[0] && rf_clean.tgen1 == tex_gen[1])
        return;
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (!feedback_is_attachment(t, fbk.det_draw)) continue;
            bool have = false;
            for (int k = 0; k < fbk.n; k++) have |= fbk.tex[k] == t;
            if (have || fbk.n == 4) continue;
            static int nosnap = -1;
            if (nosnap < 0) nosnap = getenv("SAVAGEWIND_NO_SNAPSHOT_REUSE") != NULL;
            int si = -1;
            for (int k = 0; k < 8; k++) if (fbk.snap_tex[k] == t) si = k;
            bool is_depth = feedback_same_image(t, st.rt.depth);  // (this object, or another of the bound depth image)
            bool self_write = is_depth && st.ds[0] && st.ds[1];
            TexBackend *src = vk_tex(t, true);
            Snap *existing = NULL;
            for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t && snaps[k].copy.image) existing = &snaps[k];
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            static const VkComponentMapping id = {0};
            // A depth attachment the draw only reads is sampled as it is: Vulkan allows that read-only feedback in the
            // GENERAL layout. (BOTW's light composites, fog and particles sample the depth they test against; a copy
            // each time also ended the pass: ~500 copies a frame in the Shrine of Resurrection.) Depth written earlier
            // in this pass needs a barrier first: the pass ends, without a copy.
            static int nolive = -1;
            if (nolive < 0) nolive = getenv("SAVAGEWIND_NO_LIVE_DEPTH") != NULL;
            // SAVAGEWIND_VK_SNAP_DEPTH=1 / SAVAGEWIND_VK_SNAP_GBUFFER=1 (Mali-G610 blue patches): the two reads of a bound
            // attachment below (read-only depth; a color target the draw doesn't write) take a snapshot copy instead.
            // On a tiler the attachment lives in tile memory during the pass, and the lighting read it wrong (walls,
            // rocks and barricades lit as sky); SAVAGEWIND_NO_LIVE_DEPTH=1 (all live reads) fixed it but lost the terrain.
            static int snap_depth = -1, snap_gbuf = -1;
            if (snap_depth < 0) {  // (on by default on Mali; =0 turns one off)
                bool mali = g_vk.is_mali;
                const char *d = getenv("SAVAGEWIND_VK_SNAP_DEPTH"), *g = getenv("SAVAGEWIND_VK_SNAP_GBUFFER");
                snap_depth = d ? atoi(d) != 0 : false;  // (not needed: the G-buffer half fixed the blue patches)
                snap_gbuf = g ? atoi(g) != 0 : mali;
                if (snap_depth || snap_gbuf) LOG("[vk] bound attachments read through snapshots: depth %d, G-buffer %d\n", snap_depth, snap_gbuf);
            }
            if (!nolive && !snap_depth && is_depth && depth_read_only()) {
                if (ps.ds_written) { vk_end_pass(); st.rt_dirty = true; }
                stat_feedback_live++;
                fbk.tex[fbk.n] = t;
                fbk.any_type[fbk.n] = false;
                fbk.view[fbk.n++] = vk_image_view(src, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            // A color target sampled at other mip levels: BOTW builds mip chains by rendering level n from level n-1
            // of the same (array) texture, sampling it without a view. The lookup gets a view of the levels below
            // the one being written: different subresources, no feedback loop, no copy. (The copy cost a pass and a
            // 1024x1024 copy per level, and for array lookups it gave a black texture.) The level below was written
            // by an earlier pass, which ended with a barrier.
            if (!nolive && !is_depth) {
                const NvnTexEntry *e = shader_texture_entry(sg, &infos[sg]->tex[i]);
                int ci = feedback_color_slot(pr, t);
                const NvnTextureView *cv = ci >= 0 && st.rt.has_cview[ci] ? &st.rt.cview[ci] : NULL;
                uint32_t nl = t->levels ? t->levels : 1, tl = cv && (cv->setmask & 1) ? cv->base_level : 0;
                bool sv = e && e->has_view && (e->view.setmask & 1);
                uint32_t sb = sv ? e->view.base_level : 0, sn = sv && e->view.num_levels ? e->view.num_levels : nl - sb;
                // A color target this draw doesn't write (BOTW's light composites keep the G-buffer bound with its
                // channel masks off and sample it): read as it is, like a read-only depth attachment. Written earlier
                // in this pass: the pass ends first (a barrier), still no copy.
                if (ci >= 0 && !feedback_draw_writes_color(pr->fi->out_mask, st.channel_mask, ci) && !snap_gbuf) {
                    if (ps.color_written & (1u << ci)) { vk_end_pass(); st.rt_dirty = true; }
                    stat_feedback_live++;
                    continue;
                }
                // Its sampler, when it is pinned to one level (lod_min == lod_max: BOTW's bloom pyramid reads one level
                // per pass): the level it reads, in the texture's own numbering.
                int pinned = -1;
                {
                    int slot = ((int)infos[sg]->tex[i].handle_offset - 0x20) / 8;
                    uint64_t h = slot >= 0 && slot < 32 ? st.tex[sg][slot] : 0;
                    uint32_t tsc = (uint32_t)(h >> 20) & 0xFFF;
                    const NvnSamplerDesc *sd =
                        h && st.spool && tsc < (uint32_t)st.spool->count ? &((NvnSamplerDesc *)st.spool->entries)[tsc] : NULL;
                    if (sd && sd->lod_min >= 0 && sd->lod_max - sd->lod_min < 0.5f) pinned = (int)sb + (int)sd->lod_min;
                }
                if (tl > sb || (pinned > (int)tl && pinned < (int)(sb + sn))) {
                    NvnTextureView v;
                    memset(&v, 0, sizeof v);
                    if (e && e->has_view) v = e->view;
                    v.setmask |= 1;
                    // Going back up the chain, it writes level n from a smaller level k > n (the pyramid's upsample
                    // passes add level 2 into 1, ...): the levels under n don't hold k, and the lookup clamped to level
                    // 0, the unblurred image (the bloom showed blocky, a sharp low-resolution glow stretched over the
                    // screen). A view of level k alone: the pinned lod clamps to its one level.
                    if (pinned > (int)tl) v.base_level = (uint8_t)pinned, v.num_levels = 1;
                    else v.base_level = (uint8_t)sb, v.num_levels = (uint8_t)(tl < sb + sn ? tl - sb : sn);
                    VkImageView view = vk_view(t, &v, true, false, infos[sg]->tex[i].type);
                    if (view) {
                        stat_feedback_live++;
                        fbk.tex[fbk.n] = t;
                        fbk.any_type[fbk.n] = true;
                        fbk.view[fbk.n++] = view;
                        continue;
                    }
                }
                // The same for layers: the terrain fills layer n of its height and water arrays from layer n-1 (the
                // coarser level of detail) wherever no tile of its own is loaded, sampling the array it renders into.
                // The lookup gets the layers below the one being written. (The snapshot gave array lookups a black
                // dummy: those parts of the height array stayed 0, pits with stretched walls in the ground.)
                uint32_t tly = cv && (cv->setmask & 2) ? cv->min_layer : 0;
                bool svl = e && e->has_view && (e->view.setmask & 2);
                uint32_t sbl = svl ? e->view.min_layer : 0;
                if (tly > sbl && infos[sg]->tex[i].type == TEXTYPE_2D_ARRAY) {
                    NvnTextureView v;
                    memset(&v, 0, sizeof v);
                    if (e && e->has_view) v = e->view;
                    v.setmask |= 2;
                    v.min_layer = (uint16_t)sbl;
                    v.num_layers = (uint16_t)(tly - sbl);
                    VkImageView view = vk_view(t, &v, true, false, infos[sg]->tex[i].type);
                    if (view) {
                        stat_feedback_live++;
                        fbk.tex[fbk.n] = t;
                        fbk.any_type[fbk.n] = true;
                        fbk.view[fbk.n++] = view;
                        continue;
                    }
                }
            }
            // A color target the draw samples where it writes it: BOTW's terrain ORs bits into the G channel of G-buffer
            // target 0 (fs 50fc37edcd79cf02 reads it at its own pixel), ~200 draws a frame in a row without a barrier.
            // A copy of the 1600x900 target before each draw cost a third of the frame's GPU time (copy, full barrier,
            // the pass ended and begun again). Instead the pass runs with the target as a feedback loop, and a barrier
            // inside it makes the earlier draws' writes visible to this one's reads at the same pixel; each draw sees
            // what the ones before it wrote, as with the copies. Fragment-shader reads only (a barrier inside the pass
            // reaches no vertex shader; the barrier is a feedback loop dependency, VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT, which
            // the extension requires for it). The first such draw ends the pass: it begins again with the loop enabled, and
            // from then on every pass with that target does.
            static int nofbl = -1;
            if (nofbl < 0) nofbl = getenv("SAVAGEWIND_VK_FEEDBACK_COPY") != NULL;  // (debugging) copies, as before
            if (!nofbl && sg == 1 && !is_depth && src->feedback_ok) {
                int ci = feedback_color_slot(pr, t);
                if (ci >= 0) {
                    if (!src->feedback_seen && src->nview_fmt) {  // (outside a pass: no DCC for it from now on)
                        vk_end_pass();
                        st.rt_dirty = true;
                        src->feedback_seen = true;
                        vk_texture_drop_format_list(t);
                    }
                    src->feedback_seen = true;
                    fbdump_note(t);
                    if (ps.open && !st.rt_dirty && (ps.feedback & (1u << ci))) {
                        // (opt fb_barrier: 1 after any write to it, 2 only after other draws' or clears', 3 as 1 but not
                        // between terrain draws ORing the same constant, 0 never)
                        uint64_t key = fb_or_key(ci);
                        fb_or_draw = !fb_or_draw || fb_or_draw == key ? key : 2;
                        int mode = OPT_VAL(FB_BARRIER);
                        uint8_t unsynced = mode == 1 ? ps.color_unsynced
                                           : mode == 2 ? pass_color_unsynced_other
                                           : mode == 3 ? (uint8_t)(pass_color_unsynced_other |
                                                                   ((fb_or_state & 1) && fb_or_state == key ? 0 : ps.color_unsynced))
                                                       : 0;
                        fbt_need = (uint8_t)(((ps.color_unsynced >> ci) & 1) | ((pass_color_unsynced_other >> ci) & 1) << 1);
                        if (unsynced & (1u << ci)) {
                            VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                                   .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                                   .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                                   .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                                   .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
                            VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                                   .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT,
                                                   .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
                            rec_CmdPipelineBarrier2(vk_cmd(), &di);
                            ps.color_unsynced = pass_color_unsynced_other = 0;  // (one barrier covers every target)
                            fb_or_state = 0;
                            stat_feedback_barriers++;
                            fbt_need |= 4;
                        }
                    } else {
                        vk_end_pass();
                        st.rt_dirty = true;
                        fbt_need |= 8;
                    }
                    fbk.draw = true;
                    stat_feedback_loops++;
                    continue;
                }
            }
            // One snapshot of a target per frame, later draws that sample it get that one (they miss what the frame drew
            // into it since). Each snapshot ends the pass and starts it again: on a tiler (Mali) the copies and restarts
            // were most of the GPU's frame. On by default where the device has no feedback loops (RADV on Polaris and
            // older, Intel's integrated GPUs, AMD's Windows driver for Polaris: #332): a copy before each of the
            // terrain's ~200 draws that sample their own target halved the frame rate (RTX 3060 with the loops off,
            // 1280x720: castle 65 -> 133 fps, Great Plateau 66 -> 141; the picture the same as with the loops).
            // SAVAGEWIND_VK_FEEDBACK_ONCE=0: a copy each time; =1: on wherever copies are made.
            static int once = -1;
            static uint64_t snap_frame[8], snap_pass[8];
            if (once < 0) {
                once = vk_feedback_once();
                if (once) LOG("[vk] feedback snapshots: one per target per frame, until written%s\n",
                              getenv("SAVAGEWIND_VK_FEEDBACK_ONCE") ? "" : " (no feedback loops)");
            }
            // (once: reused past draws into the target since - that is its point, a pass break and a copy saved each
            // time, ~450 a frame in the open world: refusing every one took Mali-G610 from 30 to 7 FPS. But not for
            // targets of the formats in SAVAGEWIND_VK_ONCE_STRICT_FMT (NVN format codes, default 0xa,0x25,0x38: R32F,
            // RGBA16F and 0x38), nor past a clear of the target (fbk.snap_cleared): every few seconds BOTW makes ~155
            // more draws with a shader that samples its bound 1600x900 R32F target, drawn into since its snapshot - the
            // frames where the water lost its sky reflection - and waterfall base refraction samples the RGBA16F
            // target after earlier passes drew into it (#848). SAVAGEWIND_VK_ONCE_STRICT=1: not past any write; =0: past
            // anything, as before. SAVAGEWIND_DEBUG_ONCE=1: the reuses by what came between and by format, every 2 s.)
            // Polaris (RX 570 / 580, AMD's driver and RADV alike, #1398): the water's refraction read a 0x38 target's
            // snapshot from before the terrain beside it was drawn, a see-through ghost of the bank over the water at the
            // Great Plateau's snowy lake; 0x38 is strict and once a frame too (RTX 3060 with the loops off: the ghost
            // gone, the frame rate the same, ~35% more copies).
            // Video > Scene copies, Fast (Automatic): the formats in SAVAGEWIND_VK_ONCE_FRAME_FMT (default 0x25,0x38)
            // are new past a later pass's write once a frame for each shader that reads them, not at every such read.
            // At every one, ~100 copies of the 1920x1080 scene a frame in the open world, most of them for two shaders
            // that read it ~30 and ~15 times a frame between other passes, and each copy broke the pass: the R32F target
            // drawn in the same passes went stale past a later pass too, ~45 more copies (M4 / MoltenVK, 1080p: 60 ->
            // 36 fps). Each shader's first read in a frame - the waterfall base's (#848) - still sees all earlier passes.
            static int strict = -1, odbg = -1, nsf, nff;
            static uint32_t sfmt[8], ffmt[8];
            if (once && strict < 0) {  // (all of it only with once on: other GPUs as before)
                const char *e = getenv("SAVAGEWIND_VK_ONCE_STRICT"), *f = getenv("SAVAGEWIND_VK_ONCE_STRICT_FMT");
                strict = e ? atoi(e) : 2;  // (2: by format and past clears)
                odbg = getenv("SAVAGEWIND_DEBUG_ONCE") != NULL;
                if (!f) f = "0xa,0x25,0x38";
                for (const char *q = f; *q && nsf < 8;) {
                    char *end;
                    unsigned long v = strtoul(q, &end, 0);
                    if (end == q) break;
                    sfmt[nsf++] = (uint32_t)v;
                    q = *end == ',' ? end + 1 : end;
                }
                LOG("[vk] once-a-frame snapshots not reused past a write for %d format(s) (first %#x), strict %d\n", nsf,
                    nsf ? sfmt[0] : 0, strict);
                const char *g = getenv("SAVAGEWIND_VK_ONCE_FRAME_FMT");
                if (!g) g = "0x25,0x38";
                for (const char *q = g; *q && nff < 8;) {
                    char *end;
                    unsigned long v = strtoul(q, &end, 0);
                    if (end == q) break;
                    ffmt[nff++] = (uint32_t)v;
                    q = *end == ',' ? end + 1 : end;
                }
            }
            bool fresh = si >= 0 && (fbk.snap_ok[si] || self_write);
            bool cleared = si >= 0 && !fresh && fbk.snap_cleared[si];
            bool frame_fmt = false, fmt_frame, fmt_strict = false;  // (Exact: the frame formats are strict ones, as in #848)
            if (once)
                for (int k = 0; k < nff; k++) frame_fmt |= t->format == ffmt[k];
            fmt_frame = frame_fmt && g_settings.scene_copies != SCENE_COPIES_EXACT;
            if (!fmt_frame)
                for (int k = 0; k < nsf; k++) fmt_strict |= t->format == sfmt[k];
            // (strict formats: still reused past writes in the pass the snapshot was taken for - BOTW draws into its
            // R32F target and reads it back within one pass ~34 times a frame, and a new copy each time cost half the
            // frame rate - but not past a write in a later pass: the copy then predates a whole pass of drawing)
            bool later = si >= 0 && !fresh && fbk.snap_wpass[si] > snap_pass[si];
            // ... and, within one pass, a new copy when a shader that hasn't read the target for a while (the last
            // SAVAGEWIND_VK_ONCE_NEW_FRAMES frames, 60) reads it stale; its later reads take that copy. The ~155 extra
            // draws of the frames the water lost its sky reflection are one such shader, run every ~10 s: one copy more
            // on those frames. The shaders that read it every frame keep the old copy, as before (a new copy for each
            // of them, every frame, cost frames near water).
            // Polaris (#1398): the snow's footprints flickered as dark patches. Their shader reads the frame formats' targets in
            // the pass that draws the snow under them, and got a copy of its own only in the frames where something else had
            // broken that pass. So the first stale read of a frame format by each shader in a frame takes a new copy within
            // one pass too. Elsewhere (Intel: black footprints on sand, #1066 #1579) only for the footprints' own shader:
            // 2 copies of the scene more a frame, not 9. SAVAGEWIND_VK_ONCE_PASS_READER=0: only past a later pass, as before;
            // =1: every shader.
            static struct { uint64_t fs; TexBackend *be; uint64_t frame, copied; } rd[64];  // (copied: a frame format's)
            static int new_frames = -1, pass_reader = -1;
            static uint64_t n_refresh, n_frame_copy;
            if (new_frames < 0) { const char *e = getenv("SAVAGEWIND_VK_ONCE_NEW_FRAMES"); new_frames = e && atoi(e) > 0 ? atoi(e) : 60; }
            if (pass_reader < 0) {
                const char *e = getenv("SAVAGEWIND_VK_ONCE_PASS_READER");
                // (2: the footprints' shader; every shader is 9 copies of the scene more a frame, ~4 ms on an Iris Xe, #1489)
                pass_reader = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x1002 ? 1 : 2;
                if (once) LOG("[vk] once-a-frame snapshots: a new copy for each shader's first stale read in a frame, same pass too: %s\n",
                              pass_reader == 2 ? "footprints only" : pass_reader ? "on" : "off");
            }
            bool new_reader = false, frame_copy = false;
            if (once && (fmt_strict || fmt_frame) && !fresh && si >= 0 && strict == 2) {
                uint64_t fr = renderer_present_count() + 1;
                int k = 0, old = 0;
                while (k < 64 && rd[k].fs && !(rd[k].fs == g_cur_fs_hash && rd[k].be == src)) {
                    if (rd[k].frame < rd[old].frame) old = k;
                    k++;
                }
                if (k == 64) k = old;  // (full: the least recently seen goes)
                bool same = rd[k].fs && rd[k].fs == g_cur_fs_hash && rd[k].be == src;
                if (!same) rd[k].copied = 0;
                bool in_pass = pass_reader == 1 || (pass_reader == 2 && g_cur_fs_hash == 0x60f90627d72c7d08ull);
                bool first = frame_fmt && (later || in_pass) && rd[k].copied != fr;  // (its first stale read this frame)
                if (fmt_strict && (!same || rd[k].frame + (uint64_t)new_frames < fr || first)) {
                    new_reader = true;
                    n_refresh++;
                }
                if (first) rd[k].copied = fr;
                if (fmt_frame && first) frame_copy = true, n_frame_copy++;
                rd[k].fs = g_cur_fs_hash ? g_cur_fs_hash : 1, rd[k].be = src, rd[k].frame = fr;
            }
            bool once_ok = strict == 0 || fresh || (strict == 2 && !cleared && !(fmt_strict && (later || new_reader)) && !frame_copy);
            if (odbg && !nosnap && once && si >= 0 && existing && snap_frame[si] == renderer_present_count() + 1) {
                static uint64_t n_fresh, n_draw, n_clear, n_other, n_refused, n_same, n_later, t0;
                static struct { uint32_t fmt; uint64_t n; } byf[16];
                static const char *why_other;
                if (fresh) n_fresh++;
                else {
                    if (cleared) n_clear++;
                    else if (fbk.snap_why[si] && !strncmp(fbk.snap_why[si], "draw", 4)) n_draw++;
                    else { n_other++; why_other = fbk.snap_why[si]; }
                    int k = 0;
                    while (k < 15 && byf[k].n && byf[k].fmt != t->format) k++;
                    byf[k].fmt = t->format, byf[k].n++;
                }
                if (!once_ok) n_refused++;
                if (fmt_strict && !fresh) { if (later) n_later++; else n_same++; }
                uint64_t now = SDL_GetTicksNS();
                if (!t0) t0 = now;
                if (now - t0 > 2000000000ull) {
                    char fb[256]; int o = 0;
                    for (int k = 0; k < 16 && byf[k].n && o < 220; k++) o += snprintf(fb + o, sizeof fb - o, " %#x:%llu", byf[k].fmt, (unsigned long long)byf[k].n);
                    fb[o] = 0;
                    LOG("[once] 2 s: reuses %llu up to date, %llu past draws, %llu past clears, %llu past other (%s); refused %llu | strict "
                        "formats stale: %llu same pass, %llu later pass, %llu new copies for a shader not seen lately; %llu once a frame for "
                        "a shader | stale by format:%s\n",
                        (unsigned long long)n_fresh, (unsigned long long)n_draw, (unsigned long long)n_clear, (unsigned long long)n_other,
                        why_other ? why_other : "-", (unsigned long long)n_refused, (unsigned long long)n_same,
                        (unsigned long long)n_later, (unsigned long long)n_refresh, (unsigned long long)n_frame_copy, fb);
                    n_refresh = n_frame_copy = 0;
                    n_fresh = n_draw = n_clear = n_other = n_refused = n_same = n_later = 0;
                    memset(byf, 0, sizeof byf);
                    t0 = now;
                }
            }
            if (!nosnap && once && si >= 0 && once_ok && existing && snap_frame[si] == renderer_present_count() + 1) {
                fbk.tex[fbk.n] = t;
                fbk.view[fbk.n++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            // Mali: a snapshot is reused within a pass (or frame) only. Carried into the next frame it was stale wherever the
            // frame's own invalidations missed a change (puddles white, reflections flickering as the camera turned).
            // SAVAGEWIND_VK_SNAP_REUSE=pass (Mali's default): within the pass that follows it only; =frame: within its
            // frame; =any: until a write invalidates it (elsewhere's default)
            static int reuse = -1;
            if (reuse < 0) {
                const char *e = getenv("SAVAGEWIND_VK_SNAP_REUSE");
                reuse = e ? (!strcmp(e, "pass") ? 2 : !strcmp(e, "frame") ? 1 : 0) : g_vk.is_mali ? 2 : 0;
                LOG("[vk] feedback snapshots reused: %s\n", reuse == 2 ? "within one pass" : reuse == 1 ? "within one frame" : "until written");
            }
            uint64_t this_pass = ps.open && !st.rt_dirty ? ps.serial : ps.serial + 1;
            if (!nosnap && si >= 0 && (fbk.snap_ok[si] || self_write) && existing &&
                (reuse == 0 || (reuse == 1 && snap_frame[si] == renderer_present_count() + 1) ||
                 (reuse == 2 && snap_pass[si] == this_pass))) {
                fbk.tex[fbk.n] = t;
                fbk.view[fbk.n++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            stat_feedback_copies++;
            if (!is_depth) fbdump_note(t);
            // SAVAGEWIND_LOG_FEEDBACK=<n>: 200 snapshots after the first n (what is sampled while bound)
            if (logfb < 0) logfb = getenv("SAVAGEWIND_LOG_FEEDBACK") ? (fbskip = atol(getenv("SAVAGEWIND_LOG_FEEDBACK")), 200) : 0;
            if (logfb > 0 && fbskip > 0) fbskip--;
            else if (logfb > 0) {
                logfb--;
                const NvnTexEntry *e = shader_texture_entry(sg, &infos[sg]->tex[i]);
                int ci = feedback_color_slot(pr, t);
                const NvnTextureView *cv = ci >= 0 && st.rt.has_cview[ci] ? &st.rt.cview[ci] : NULL;
                LOG("[feedback] fs %016llx @%llx %s %ux%u fmt %#x levels %u | target view mask %#x level %u layer %u+%u | sampled view %d mask %#x "
                    "level %u+%u layer %u+%u | stage %d t%d target %d of %d out %#x mask %#x blend %d draws since %u\n", (unsigned long long)g_cur_fs_hash, (unsigned long long)st.program->stages[1].code_addr, is_depth ? "depth" : "color", src->width, src->height, t->format,
                    t->levels, cv ? cv->setmask : 0, cv ? cv->base_level : 0, cv ? cv->min_layer : 0, cv ? cv->num_layers : 0,
                    e ? e->has_view : -1, e && e->has_view ? e->view.setmask : 0, e && e->has_view ? e->view.base_level : 0,
                    e && e->has_view ? e->view.num_levels : 0, e && e->has_view ? e->view.min_layer : 0,
                    e && e->has_view ? e->view.num_layers : 0, sg, i, ci, st.rt.ncolor, pr->fi->out_mask, st.channel_mask,
                    ci >= 0 ? (int)((st.color_state[0] >> ci) & 1) : -1, fb_draws);
                fb_draws = 0;
            }
            vk_end_pass();
            TexBackend *dst = snapshot_image(t, src);
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            gp_mark(cb, "feedback snapshot %ux%u fmt %d", src->width, src->height, src->format);
            VkImageCopy rg = {.srcSubresource = {src->aspect, 0, 0, 1}, .dstSubresource = {src->aspect, 0, 0, 1},
                              .extent = {src->width, src->height, 1}};
            rec_CmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            if (g_debug_frame && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd);
                debug_save_depth(src, path);
                snprintf(path, sizeof path, "build/fbdepth_%03d_snap.pgm", nd++);
                debug_save_depth(dst, path);
                cb = vk_cmd();
            }
            fbk.tex[fbk.n] = t;
            fbk.any_type[fbk.n] = false;
            fbk.view[fbk.n++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
            if (si < 0) { static int rr; si = rr++ & 7; fbk.snap_tex[si] = t; }
            fbk.snap_mask |= (uint8_t)(1u << si);
            fbk.snap_ok[si] = true;
            fbk.snap_cleared[si] = false;
            fbk.snap_wpass[si] = 0;
            fbk.snap_be[si] = src;
            snap_frame[si] = renderer_present_count() + 1;  // (+1: 0 is never a frame's)
            snap_pass[si] = ps.serial + 1;  // (the pass that begins next, after this one ends)
            st.rt_dirty = true;
        }
    if (!fbk.n && !fbk.draw)
        rf_clean = (__typeof__(rf_clean)){pr->vi, pr->fi, st.tpool, rt_gen, tex_gen[0], tex_gen[1]};
    else
        rf_clean.vi = NULL;
}

// ================================================================== resource binding
// Shadow maps made bigger than the game's (Video > Shadow resolution, textures.c RS_SHADOW): the shaders that filter
// them offset their taps by a texel size the game passes in a constant buffer (BOTW's deferred sun shadow passes:
// c[4] words 212-213 = 1/896, four taps at +-0.5 texel). Left as is, the taps stay a console texel apart, several
// texels of the bigger map: the penumbra breaks into steps. In draws that sample such a map, that pair in the
// fragment stage's constant buffers becomes the map's own texel size (1/2048, 1/4096): the same filter, finer.

static bool sdw_patch(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    static struct { uint64_t addr, size, gen, serial, seq; uint32_t gw, gh; float s; bool found; VkDescriptorBufferInfo d; } memo[8];
    __typeof__(memo[0]) *m = &memo[(addr >> 8) & 7];
    uint64_t gen = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED), seq = vk_pending_seq();
    if (m->addr == addr && m->size == size && m->gen == gen && m->serial == uub_serial && m->seq == seq &&
        m->gw == drw.sdw_fix.gw && m->gh == drw.sdw_fix.gh && m->s == drw.sdw_fix.s) {
        if (m->found) *out = m->d;
        return m->found;
    }
    *m = (__typeof__(*m)){.addr = addr, .size = size, .gen = gen, .serial = uub_serial, .seq = seq, .gw = drw.sdw_fix.gw,
                          .gh = drw.sdw_fix.gh, .s = drw.sdw_fix.s};
    static long long off = -1;  // SAVAGEWIND_NO_SHADOW_TEXEL_FIX=<presented frame>: the game's value from then on (A/B)
    if (off < 0) off = getenv("SAVAGEWIND_NO_SHADOW_TEXEL_FIX") ? atoll(getenv("SAVAGEWIND_NO_SHADOW_TEXEL_FIX")) : 0;
    if (off && renderer_present_count() + 1 >= (uint64_t)off) return false;
    const float *g = (const float *)(uintptr_t)addr;
    float tx = 1.0f / (float)drw.sdw_fix.gw, ty = 1.0f / (float)drw.sdw_fix.gh;
    static float buf[0x10000 / 4];
    static int nlog;
    uint64_t nw = size / 4;
    for (uint64_t i = 0; i + 1 < nw; i += 2) {  // (a vec2: 8-byte aligned)
        if (fabsf(g[i] - tx) > tx * 1e-5f || fabsf(g[i + 1] - ty) > ty * 1e-5f) continue;
        if (!m->found) memcpy(buf, g, nw * 4);
        m->found = true;
        buf[i] = tx / drw.sdw_fix.s;
        buf[i + 1] = ty / drw.sdw_fix.s;
        if (nlog < 4) {
            nlog++;
            LOG("[shadow] %ux%u map at %ux%u: texel size %g -> %g (constant buffer %llx word %llu)\n", drw.sdw_fix.gw, drw.sdw_fix.gh,
                (unsigned)lroundf(drw.sdw_fix.gw * drw.sdw_fix.s), (unsigned)lroundf(drw.sdw_fix.gh * drw.sdw_fix.s), tx, buf[i],
                (unsigned long long)addr, (unsigned long long)i);
        }
    }
    if (m->found) m->d = *out = ubo_span(vk_transient_copy(buf, size, 256), size);
    return m->found;
}

// BOTW's half-size passes on a scaled scene: the draws that bring its half-size buffers (lighting, the sun's shadow
// mask, the clouds) back to the full image pick, per pixel, the half-size texel whose depth is nearest (the deferred
// lighting's fs 966dae9aeabc743a and its variants, the clouds' fs c233c59930c7a676: textureGather of the half-size
// depth, then the sample point moved toward the best texel). The gather reads the scaled image's texels; the move is
// in the game's: the vertex shader takes the texel grid from a constant row (c[3] row 18 = 1600, 900, 1/1600, 1/900,
// the scene's size), the clouds take the step from a fragment constant (c[3] row 2 words 2-3: 1/800, 1/450). Scaled
// 3.2 times (5120x2160), each pixel's lighting came from up to three texels off: a light, beaded line along every
// depth edge (around Link, along grass and leaves), distant trunks filled with sky, and around distant mountains and
// Hyrule Castle a light band of sky with no cloud. In draws that gather from a texture at their target's scale, a
// vertex constant row (w, h, 1/w, 1/h) with (w, h) the target's size times 1/4 .. 4 is made that size times the
// gathered texture's own scale (its allocated size over the game's: each scaled size is rounded on its own), and a
// fragment constant pair (1/w, 1/h) of the gathered texture's size becomes its allocated texel: the same choice in the
// scaled image's texels. At the game's own size nothing changes. SAVAGEWIND_NO_UPSAMPLE_FIX=1: as before.

static bool up_patch(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    static struct { uint64_t addr, size, gen, serial, seq; uint32_t gw, gh; float sx, sy; bool found; VkDescriptorBufferInfo d; } memo[8];
    __typeof__(memo[0]) *m = &memo[(addr >> 8) & 7];
    uint64_t gen = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED), seq = vk_pending_seq();
    if (m->addr == addr && m->size == size && m->gen == gen && m->serial == uub_serial && m->seq == seq &&
        m->gw == drw.up_fix.gw && m->gh == drw.up_fix.gh && m->sx == drw.up_fix.sx && m->sy == drw.up_fix.sy) {
        if (m->found) *out = m->d;
        return m->found;
    }
    *m = (__typeof__(*m)){.addr = addr, .size = size, .gen = gen, .serial = uub_serial, .seq = seq, .gw = drw.up_fix.gw,
                          .gh = drw.up_fix.gh, .sx = drw.up_fix.sx, .sy = drw.up_fix.sy};
    const float *g = (const float *)(uintptr_t)addr;
    static float buf[0x10000 / 4];
    static int nlog;
    uint64_t nw = (size < sizeof buf ? size : sizeof buf) / 4;
    for (uint64_t i = 0; i + 3 < nw; i += 4) {  // (a vec4: 16-byte aligned)
        float w = g[i], h = g[i + 1];
        if (!(w >= 16 && h >= 16) || fabsf(w * g[i + 2] - 1) > 1e-5f || fabsf(h * g[i + 3] - 1) > 1e-5f) continue;
        // (to a texel of the target at that factor: a half-size buffer of an odd size is rounded down, so with the
        // game's dynamic resolution (1520x855: 760x427) the grid is 1520x855, not 2 x 427; missed, the lighting's and
        // the fog's half-size buffers were read off by up to a scaled texel in every frame below 1600x900, #942)
        bool match = false;
        for (int k = -2; k <= 2 && !match; k++) {
            float f = k < 0 ? 1.0f / (float)(1 << -k) : (float)(1 << k), tol = f < 1 ? 0 : f - 1;
            match = fabsf(w - (float)drw.up_fix.gw * f) <= tol && fabsf(h - (float)drw.up_fix.gh * f) <= tol;
        }
        if (!match) continue;
        if (!m->found) memcpy(buf, g, nw * 4);
        m->found = true;
        buf[i] = w * drw.up_fix.sx, buf[i + 1] = h * drw.up_fix.sy;
        buf[i + 2] = g[i + 2] / drw.up_fix.sx, buf[i + 3] = g[i + 3] / drw.up_fix.sy;
        if (nlog < 4) {
            nlog++;
            LOG("[upsample] %ux%u target at %.2fx%.2f: texel grid %gx%g -> %gx%g (vertex constant buffer %llx row %llu)\n",
                drw.up_fix.gw, drw.up_fix.gh, drw.up_fix.sx, drw.up_fix.sy, w, h, buf[i], buf[i + 1], (unsigned long long)addr,
                (unsigned long long)(i / 4));
        }
    }
    if (m->found) m->d = *out = ubo_span(vk_transient_copy(buf, nw * 4, 256), nw * 4);
    return m->found;
}

static bool up_patch_frag(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    static struct { uint64_t addr, size, gen, serial, seq; uint32_t tw, th, aw, ah; bool found; VkDescriptorBufferInfo d; } memo[8];
    __typeof__(memo[0]) *m = &memo[(addr >> 8) & 7];
    uint64_t gen = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED), seq = vk_pending_seq();
    if (m->addr == addr && m->size == size && m->gen == gen && m->serial == uub_serial && m->seq == seq &&
        m->tw == drw.up_fix.tw && m->th == drw.up_fix.th && m->aw == drw.up_fix.aw && m->ah == drw.up_fix.ah) {
        if (m->found) *out = m->d;
        return m->found;
    }
    *m = (__typeof__(*m)){.addr = addr, .size = size, .gen = gen, .serial = uub_serial, .seq = seq, .tw = drw.up_fix.tw,
                          .th = drw.up_fix.th, .aw = drw.up_fix.aw, .ah = drw.up_fix.ah};
    if (!drw.up_fix.tw || !drw.up_fix.th || (drw.up_fix.tw == drw.up_fix.aw && drw.up_fix.th == drw.up_fix.ah)) return false;
    const float *g = (const float *)(uintptr_t)addr;
    float tx = 1.0f / (float)drw.up_fix.tw, ty = 1.0f / (float)drw.up_fix.th;
    static float buf[0x10000 / 4];
    static int nlog;
    uint64_t nw = (size < sizeof buf ? size : sizeof buf) / 4;
    for (uint64_t i = 0; i + 1 < nw; i += 2) {  // (a vec2: 8-byte aligned)
        if (fabsf(g[i] - tx) > tx * 1e-5f || fabsf(g[i + 1] - ty) > ty * 1e-5f) continue;
        if (!m->found) memcpy(buf, g, nw * 4);
        m->found = true;
        buf[i] = 1.0f / (float)drw.up_fix.aw, buf[i + 1] = 1.0f / (float)drw.up_fix.ah;
        if (nlog < 4) {
            nlog++;
            LOG("[upsample] %ux%u texture at %ux%u: fragment texel size %g %g -> %g %g (constant buffer %llx word %llu)\n",
                drw.up_fix.tw, drw.up_fix.th, drw.up_fix.aw, drw.up_fix.ah, tx, ty, buf[i], buf[i + 1], (unsigned long long)addr,
                (unsigned long long)i);
        }
    }
    if (m->found) m->d = *out = ubo_span(vk_transient_copy(buf, nw * 4, 256), nw * 4);
    return m->found;
}

// The views widened to the window (output_scale.c rt_persp), in draws into the final image (RS_OUT) whose vertex
// constant buffer c3 starts with a symmetric perspective matrix (the HUD's and menus' layers: nn::ui2d's vertex block,
// the matrix in c3[0-3], the view in c3[4-6], the pane's rectangle - width, height, left, top - in c3[33]):
// - a layer whose matrix the game made without sead's projection classes (the menus' selection cursor) still projects
//   16:9, and its pieces landed where the unwidened view puts them: it gets the widened matrix;
// - a pane that covers the layer's whole 16:9 width, and not much more (a fade, a loading screen's black, the menus'
//   blurred picture of the game - a picture of the wider scene), covered only the middle of the wider picture: it
//   gets the 16:9 matrix, which stretches it over the whole window. (The start screen is shown 16:9 with bars:
//   output_scale.c.) A pane much wider than the screen (the world map's picture) is not stretched (#253).
// On a taller window (16:10, 4:3: shape < 1, #125) the same vertically: the layers' matrices get m11 x shape, and a
// pane over the whole 16:9 height gets the 16:9 matrix.
// - a pause frame's vertical ends get the same matrix as the horizontal pieces they meet, so their
//   line, inset, and shadow all meet the corners when the frame spans a wider window.
// In a copy of the buffer, as rt_persp makes them: m00 / shape on a wider window, m11 x shape on a narrower one.
// - a pane wholly past the edges (a layout's parts kept off screen: a pane with a texture nothing draws into, at the
//   inventory's description box) is not drawn (drw.hud_clip, scissor_rect), as it is never seen on the console.
// SAVAGEWIND_NO_HUD_FIX=1: off (Gameplay > HUD size, hud_scale.h, stays).
static bool hud_frame_end(const float *g, const float *mv, const float *rc, float m00, float shape) {
    if (!framepace_menu_ui() || mv[8] || mv[9] || mv[11] >= 0) return false;
    // ui2d's window block has four border margins at c3[26] and its parent window size at c3[27].
    // The piece rectangle at c3[33] is local to that window: a right end touches the top/right
    // parent corners; a left end touches the bottom/left corners. The long horizontal pieces use
    // the same view and parent bounds. Match those relationships, rather than one layout's pixels.
    float w = g[108], h = g[109], ew = rc[0], eh = rc[1];
    if (!isfinite(w) || !isfinite(h) || w <= 0 || h <= 0 || ew <= 0 || ew >= w || eh <= ew || eh >= h) return false;
    float tol = 8 * FLT_EPSILON * fmaxf(1.0f, fmaxf(w, h));
    bool width_margin = false, height_margin = false;
    for (int k = 104; k < 108; k++) {
        width_margin |= isfinite(g[k]) && fabsf(ew - g[k]) <= tol;
        height_margin |= isfinite(g[k]) && fabsf(h - eh - g[k]) <= tol;
    }
    if (!width_margin || !height_margin) return false;
    bool right = fabsf(rc[2] + ew - w * 0.5f) <= tol && fabsf(rc[3] - h * 0.5f) <= tol;
    bool left = fabsf(rc[2] + w * 0.5f) <= tol && fabsf(rc[3] - eh + h * 0.5f) <= tol;
    // Project the adjacent top or bottom piece, whose size is (window - this end's margins).
    // It must pass the same full-width test as the real horizontal draw; small windows stay untouched.
    float span = (fabsf(mv[0]) * (w - ew) + fabsf(mv[1]) * (h - eh)) * m00 / -mv[11];
    // (and not much wider: the System page's frame, 4660 wide strips that slide between pages, keeps its 16:9 layout
    // as hud_patch keeps those strips; its ends widened went off the 16:9 cut and its corners and the top band's end
    // were missing on an ultrawide window, #1551)
    bool end = (right || left) && span >= 2 / shape - 0.02f && span <= 2 * (1.05f / shape + 0.01f);
    if (end && g_debug_frame)
        LOG("[hud-frame] end %.3f %.3f %.3f %.3f from window %.3fx%.3f (span %.3f)\n",
            ew, eh, rc[2], rc[3], w, h, span);
    return end;
}

// AppMap draws its terrain into a fixed 1500x720 layout capture (at 1.5x). Let the
// same texture contain more rows of terrain, then undo that scale on the display quad.
static bool map_capture_patch(const float *g, uint64_t size, float shape, VkDescriptorBufferInfo *out) {
    const NvnTexture *rt = st.rt.color[0];
    if (rt->width != 2250 || rt->height != 1080 || rt->format != 0x3d ||
        fabsf(g[0] - 2.0f / 1500) > 1e-6f || fabsf(g[5] - 2.0f / 720) > 1e-6f || g[15] != 1)
        return false;
    static float buf[0x10000 / 4];
    uint64_t n = size > sizeof buf ? sizeof buf : size;
    memcpy(buf, g, n);
    for (int k = 4; k < 8; k++) buf[k] *= shape;
    *out = ubo_span(vk_transient_copy(buf, n, 256), n);
    return true;
}

// With Wide view a speech bubble (HUD_BUBBLES) narrows about the point the game projects its speaker to; the last bubble
// pane drawn leaves that point here (x on the window, -1..1) for the text drawn in it after. marker_pane_x: the pane of
// those or of the world's markers, its own offset off that point (runtime/ui_layout.c nvn_ui_pane_x, over its x scale),
// which Wide view doesn't widen. The same in y (marker_pane_y: a bubble's alone) on a window taller than 16:9.
static float bubble_anchor_x, bubble_anchor_y, marker_pane_x, marker_pane_y;
static bool marker_on_screen;  // (the pane is one of the markers layout's placed on the screen: ui_layout.c, the extra wheels)
static bool bubble_anchor_set;

// The two programs that show the Hero's Path on the map (AppMap): its lines, drawn into a 1280x720 picture first.
static bool hero_path_draw(void) {
    return g_cur_fs_hash == UINT64_C(0xca6df6204dfb7a13) || g_cur_fs_hash == UINT64_C(0xd393b86d514e9c9b);
}

static bool hud_patch_at(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_NO_HUD_FIX") != NULL;
    extern float output_view_shape(void);
    float shape = off ? 1 : output_view_shape();
    if (size < 64 || !st.rt.ncolor || !st.rt.color[0]) return false;
    const float *g = (const float *)(uintptr_t)addr;
    // (a markers pane placed on the screen: the extra stamina wheels beside the sword icon, Pa_GanbariEx_00, which
    // ui_layout.c marks. Every other pane of the layout is on the world, also those the game places at the point it
    // projects them to, which looks the same: the stamina wheel over Link, enemies' arrows and gauges, items' names.
    // Taken by their place (all of it the pane's own offset, more than 320 out), their rings came apart (#1479) and
    // those out at the sides went to the window's edge or stayed unwidened, off what they belong to (#1552). While Link
    // sprints the game moves the extra wheels next to the wheel over him, from where it projects him: there ui_layout.c
    // sends their gap off that wheel, under 320, and they follow it, #1479.)
    hud_screen_pane = (hud_scope.kind & HUD_MARKERS) && marker_on_screen && size >= 28 * 4 && fabsf(marker_pane_x) > 320 &&
                      fabsf(g[16 + 3] - hypotf(g[16 + 0], g[16 + 4]) * marker_pane_x) < 1e-3f * fabsf(g[16 + 3]);
    bool map_layout = shape >= 0.75f && shape < 1;
    bool tall_map = map_layout && (hud_kind() == UI_LAYOUT_MENU ||
                    (hud_kind() == UI_LAYOUT_NONE && output_tall_map(shape)));
    // The terrain capture is prepared before AppMap switches presentation. Its fixed target
    // must already contain the taller view on the first visible map frame.
    if (map_layout && map_capture_patch(g, size, shape, out)) return true;
    TexBackend *tb = (TexBackend *)st.rt.color[0]->backend;
    // A Divine Beast's model on the HUD (the hologram by the minimap inside it): drawn into a 768x432 target, a 16:9
    // scene target that is widened with the views (textures.c RS_SCENE, output_scale.c rt_persp), then shown whole in
    // the quad's 16:9 place, so the model came out 1/shape as wide on a wider window (#1552). The quad's texture
    // matrix (c3[9-10]: u and v rows) takes the target's middle 16:9 part instead. Captures at their own scale on both
    // axes (the map's, the minimap's: RS_MAP) are left alone.
    bool capture_crop = false;
    if (shape > 1 && size >= 140 * 4 && g_cur_fs_hash == UINT64_C(0xc94630386244616e) && drw.capture_tex) {
        TexBackend *cb = (TexBackend *)drw.capture_tex->backend;
        capture_crop = cb && cb->rs_group == RS_SCENE && cb->sy > 0 && fabsf(cb->sx / cb->sy / shape - 1) < 0.02f;
    }
    // MessageDialog captures the background before drawing each window. Its crop uses a separate
    // source rectangle; translating the pane alone makes the captured location title/choice text repeat.
    // On every taller window, not only a docked conversation: the window's pane is laid out in the middle 16:9
    // part, while the final image's rows are the whole taller view, so the console-UV crop took rows from higher
    // up than the pane covers. The dye shop's five-ingredients screen draws its capture as a 600-row band over the
    // middle of the screen, and Link showed two pairs of eyes there (#947). On a wider window the same across: the
    // crop took columns from a 16:9 width of the wider view, and a 21:9 screen's conversation box showed the scene
    // beside it, a second Link or NPC in the box (#1093).
    if ((!tb || tb->rs_group != RS_OUT) && shape > 0 && shape != 1 && size >= 27 * 4 &&
        g_cur_fs_hash == UINT64_C(0x90b79e85a3d120e3) && st.program &&
        hmix(1469598103934665603ull, (const void *)(uintptr_t)(st.program->stages[0].code_addr + 0x30), 0x200) ==
        UINT64_C(0x33067840cc99b18a)) {
        ShaderTexture texture = {.handle_offset = 0x20};
        NvnTexture *src = shader_texture_object(1, &texture);
        TexBackend *source = src ? (TexBackend *)src->backend : NULL;
        if (source && source->rs_group == RS_OUT) {
            static float crop[0x10000 / 4];
            uint64_t n = size > sizeof crop ? sizeof crop : size;
            memcpy(crop, g, n);
            // (the Camera rune's picture is a whole-picture capture too and is left whole: what it reads already holds
            // the 16:9 frame. Cropped by the window's shape it showed the middle quarter of the frame, stretched, at
            // 32:9 with Fill wide screens on, #1251)
            // The world map's zoom blur (1280x720, for the 80 frames of a zoom) is a whole-picture capture as well, but
            // is laid over the 16:9 map alone: uncropped, the map squeezed to 1/shape as wide at every zoom (#1243)
            bool map_zoom = shape > 1 && framepace_map_ui() && st.rt.color[0]->width == 1280 && st.rt.color[0]->height == 720 &&
                            crop[24] >= 0.999f && crop[25] >= 0.999f;
            if (map_zoom) crop[24] /= shape;
            if (map_zoom || hud_capture_crop(crop, shape, hud_layout_dy(shape))) {
                *out = ubo_span(vk_transient_copy(crop, n, 256), n);
                return true;
            }
        }
    }
    if (!tb || tb->rs_group != RS_OUT) return false;
    // A pause menu's panes are laid out to be cut by the console's 16:9 screen: a frame running on past its side, the
    // next page's panels and labels waiting there, a frame's ends while the menu opens (the game then takes the
    // picture it blurs for the menu's background, and they stayed in it). On a wider window they are cut at the 16:9
    // screen's sides too (drw.hud_cut, scissor_rect), but not the panes stretched over the whole window (the blurred
    // picture of the game, a fade).
    bool menu_cut = shape > 1 && !off && (framepace_menu_ui() || framepace_map_ui());
    // The loading screen on a wider window shows at 16:9 (output_scale, #98), but the status icons it draws over its
    // tip (hearts, stamina, rupees, the figures) use a layout projection the game made in play, widened to the window
    // (rt_persp): they came out squeezed toward the middle, 1/shape as wide (#805). Back to 16:9 here. The scope's frame
    // on a taller window shows at 16:9 too (#1189, runtime/ui_layout.c ui_scope_frame_up), its projection made for the
    // taller window: the frame came out shape as tall, the world showing above and below it. Back to 16:9 by rows.
    extern bool ui_scope_frame_up(void);
    if (shape == 1 && size >= 64 && g[0] > 0 && g[5] != 0 && (framepace_loading_ui() || ui_scope_frame_up())) {  // (text: m11 < 0)
        float ws = output_window_shape();
        if ((ws > 1.005f || ws < 0.995f) && fabsf(fabsf(g[5]) / g[0] - 16.0f / 9.0f * ws) < 0.002f * fmaxf(ws, 1)) {
            static float lbuf[0x10000 / 4];
            uint64_t n = size > sizeof lbuf ? sizeof lbuf : size;
            memcpy(lbuf, g, n);
            for (int k = 0; k < 4; k++)  // (clip x on a wider window, clip y on a taller one: the whole row, a pane's position too)
                if (ws > 1) lbuf[k] *= ws;
                else lbuf[4 + k] /= ws;
            *out = ubo_span(vk_transient_copy(lbuf, n, 256), n);
            return true;
        }
    }
    float hud_s = hud_scale_now();
    if (shape == 1 && hud_s == 1) return false;
    bool world_3d = (hud_scope.kind & HUD_WORLD_3D) != 0;
    int edge_mode = hud_edges_now(shape);
    bool hud_edge_active = edge_mode != 0;
    // (a page's last frames as it closes: not the HUD that comes back in them)
    bool pause_edges = output_pause_extra_y() > 0 && (framepace_menu_ui() || hud_kind() == UI_LAYOUT_NONE);
    float edge_x = 1 / fmaxf(shape, 1), edge_y = fminf(shape, 1);  // (where the 16:9 HUD ends on this window)
    // AppHome's first map-frame fog strip follows the world labels and marker panes.
    if (tall_map && g_cur_fs_hash == UINT64_C(0x3911f651724ed296) &&
        size >= 28 * 4 && g[14] == -1 && g[15] == 0 && fabsf(g[23]) == 304)
        map_chrome_frame = renderer_present_count();
    bool map_chrome = tall_map && map_chrome_frame == renderer_present_count();
    // ui2d text combines the projection and each label's position into this smaller, Y-flipped matrix.
    // A cached 16:9 projection can survive a live resize; scale the whole X row so glyph widths and
    // positions follow the widened HUD together.
    if (shape >= 1 && size == 128 && g[0] > 0 && g[5] < 0 && g[14] == -1 && g[15] > 0 &&
        !g[1] && !g[2] && !g[4] && !g[6] && !g[8] && !g[9] && !g[12] && !g[13] &&
        hud_text_flat(-g[5] / g[0], shape)) {
        float text_matrix[32];
        memcpy(text_matrix, g, sizeof text_matrix);
        for (int k = 0; k < (world_3d ? 3 : 4); k++) text_matrix[k] /= shape;
        // (a speech bubble's text: about its speaker's point, as the bubble narrows, not about the text's own start: with Wide
        // view the words began left of the bubble, #1479)
        if (world_3d && (hud_scope.kind & HUD_BUBBLES) && bubble_anchor_set && shape > 1)
            text_matrix[3] = g[3] / shape + bubble_anchor_x * g[15] * (1 - 1 / shape);
        drw.hud_cut = menu_cut;
        float lx, ly;
        hud_combined_layout_xy(text_matrix, shape, &lx, &ly);
        float tx = text_matrix[3] / text_matrix[15], ty = text_matrix[7] / text_matrix[15];
        if (hud_s != 1 && !hud_context_native(shape, tx, ty, edge_x, edge_y) &&
            !(hud_quick && hud_quick_keeps(tx, ty, edge_x, edge_y)))
            hud_scale_matrix(text_matrix, hud_s, hud_anchor_now(tx, edge_x, 0), hud_anchor_now(ty, edge_y, 1));
        if (!world_3d && hud_edge_active && shape > 1 && !hud_context_native(shape, tx, ty, edge_x, edge_y) &&
            hud_edge_moves(edge_mode, ty, edge_y) && !(hud_quick && hud_quick_bar(tx, ty, edge_x, edge_y)) &&
            !hud_shop_pane(lx, ly)) {
            float dx = hud_edge_dx(hud_anchor_now(tx, edge_x, 0), edge_x, shape);
            if (dx != 0) hud_edge_matrix_x(text_matrix, dx);
        }
        *out = ubo_span(vk_transient_copy(text_matrix, sizeof text_matrix, 256), sizeof text_matrix);
        return true;
    }
    // Combined projection/view matrices also include ui2d glyphs that already use the taller view.
    // Keep their projection and apply the same HUD placement as their captured shadow or button plate.
    float combined_scale[2];
    if (hud_combined_shape_at(g, size, shape, combined_scale, hud_kind() == UI_LAYOUT_TALK)) {
        drw.hud_cut = menu_cut;
        static float buf[0x10000 / 4];
        uint64_t n = size > sizeof buf ? sizeof buf : size;
        memcpy(buf, g, n);
        buf[0] *= combined_scale[0];
        if (!world_3d || shape <= 1) buf[3] *= combined_scale[0];
        buf[5] *= combined_scale[1];
        if (!world_3d || shape >= 1) buf[7] *= combined_scale[1];
        // (the text of a bubble or a marker on a taller window, made with the taller projection: its point back where the game
        // projects it, as the box's and the arrow's panes are below. Left, the words sat low in the bubble, at its bottom
        // edge once it was high on the window, and a name over its arrow, #1551)
        // (a bubble's: only its speaker's point, the text's offset off it stays as the box's does)
        if (world_3d && shape < 1 && (hud_scope.kind & HUD_BUBBLES) && bubble_anchor_set)
            buf[7] = g[7] * (combined_scale[1] == 1 ? 1 : shape) + bubble_anchor_y * g[15] * (1 - shape);
        else if (world_3d && shape < 1 && combined_scale[1] == 1) buf[7] /= shape;
        float lx, ly;
        hud_combined_layout_xy(buf, shape, &lx, &ly);
        float tx = buf[3] / buf[15], ty = buf[7] / buf[15];
        if (hud_s != 1 && !hud_context_native(shape, tx, ty, edge_x, edge_y) &&
            !(hud_quick && hud_quick_keeps(tx, ty, edge_x, edge_y)))
            hud_scale_matrix(buf, hud_s, hud_anchor_now(tx, edge_x, 0), hud_anchor_now(ty, edge_y, 1));
        if (pause_edges) hud_edge_matrix(buf, hud_pause_edge_dy(ty, shape));
        hud_edge_matrix(buf, hud_layout_dy(shape));
        if (map_chrome && fabsf(ty) > shape * (200.0f / 360))
            hud_edge_matrix(buf, copysignf(1 - shape, ty));
        if (!world_3d && hud_edge_active && !hud_context_native(shape, tx, ty, edge_x, edge_y) && hud_edge_moves(edge_mode, ty, edge_y) &&
            !(hud_quick && hud_quick_bar(tx, ty, edge_x, edge_y)) && !hud_shop_pane(lx, ly)) {
            float ay = hud_anchor_now(ty, edge_y, 1);
            float dx = hud_edge_dx(hud_anchor_now(tx, edge_x, 0), edge_x, shape);
            float dy = hud_edge_dy(ay, edge_y, shape);
            if (dx != 0) hud_edge_matrix_x(buf, dx);
            if (dy != 0) hud_edge_matrix(buf, dy);
        }
        *out = ubo_span(vk_transient_copy(buf, n, 256), n);
        return true;
    }
    // The world map's stamps (#514) and its other 2D sprites: no projection, four values of their own (a stamp: its
    // place in the stamp atlas), then a 2D transform straight to clip space, the sprite's place on the 16:9 screen (rows
    // x: scale 0 0 offset, y: 0 scale 0 offset, 0 0 0 -1). Unchanged they spread over the whole wider window while the
    // map and its icons keep the 16:9 layout, so the stamps slid ~shape x faster than the map when it scrolled. On a
    // wider window they narrow like the rest. Taller windows compress their Y scale and translation together,
    // matching the map's projection in both the full-height layout and the centered 16:9 fallback.
    // (The same shader's whole-screen quads, scale 2, are left as they are.)
    // The minimap in play draws the stamps with the same sprites (fs b520e54424fafa3e in 1.9.0). They narrow the same
    // way and then follow the minimap's panes: HUD size around the minimap's anchor and HUD at edges to the window's
    // corner. Left as they were, a stamp sat away from its place on the minimap and drifted as Link moved, out of the
    // minimap at a HUD size other than 100 % (16:9 too); on a 21:9 window without HUD at edges it wasn't drawn at all.
    bool full_map = framepace_map_ui();
    bool minimap = !full_map && !hud_native_layout() && !framepace_menu_ui() && !framepace_title_ui() &&
                   !framepace_loading_ui();
    // (Mirrored world's are flipped: a negative x scale, hud_mirror_patch)
    if ((full_map ? shape != 1 : minimap) && size >= 64 && g[4] && fabsf(g[4]) < 1 && (g[4] > 0 || rt_mirror()) && !g[5] && !g[6] && !g[8] &&
        g[9] > 0 && g[9] < 1 && !g[10] && !g[12] && !g[13] && !g[14] && g[15] == -1) {
        static float buf[0x10000 / 4];
        uint64_t n = size > sizeof buf ? sizeof buf : size;
        memcpy(buf, g, n);
        if (shape > 1) buf[4] /= shape, buf[7] /= shape;
        else if (shape < 1) buf[9] *= shape, buf[11] *= shape;
        // (on the map, cut at the 16:9 screen's sides like the rest of it: the stamps scrolled past them were drawn on
        // the bars beside the map on a wider window, where the console's screen ends, #1552)
        if (full_map) drw.hud_cut = menu_cut;
        if (minimap) {  // (rows x: scale 0 0 offset, y: 0 scale 0 offset; the offset is the sprite's place)
            float tx = buf[7], ty = buf[11];
            float ax = hud_anchor_now(tx, edge_x, 0), ay = hud_anchor_now(ty, edge_y, 1);
            if (hud_s != 1 && !hud_context_native(shape, tx, ty, edge_x, edge_y)) {
                buf[4] *= hud_s, buf[7] = hud_s * buf[7] + (1 - hud_s) * ax;
                buf[9] *= hud_s, buf[11] = hud_s * buf[11] + (1 - hud_s) * ay;
            }
            if (hud_edge_active && !hud_context_native(shape, tx, ty, edge_x, edge_y) && hud_edge_moves(edge_mode, ty, edge_y)) {
                buf[7] += hud_edge_dx(ax, edge_x, shape);
                buf[11] += hud_edge_dy(ay, edge_y, shape);
            }
        }
        *out = ubo_span(vk_transient_copy(buf, n, 256), n);
        return true;
    }
    if (!(g[0] > 0 && g[5] > 0 && g[14] == -1 && !g[1] && !g[2] && !g[3] && !g[4] && !g[6] && !g[7] && !g[8] && !g[9] &&
          !g[12] && !g[13] && !g[15])) {
        // (ui2d text whose projection and position are combined and already wide: the next page's labels)
        if (size == 128 && g[0] > 0 && g[5] < 0 && g[14] == -1 && g[15] > 0) drw.hud_cut = menu_cut;
        return false;
    }
    bool tall = shape < 1;  // (a taller window: the view widened vertically, m11 x shape)
    drw.hud_cut = menu_cut;
    float ratio = g[5] / g[0], flat = 16.0f / 9.0f, wide = flat * shape;
    bool is_flat = fabsf(ratio - flat) < 0.002f, is_wide = fabsf(ratio - wide) < 0.002f * fmaxf(shape, 1.0f);
    if (!is_flat && !is_wide) return false;
    float m00 = is_flat && !tall ? g[0] / shape : g[0];  // the widened matrix's
    float m11 = is_flat && tall ? g[5] * shape : g[5];
    if (tall_map && size >= 34 * 16 && g[132] == 1500 && g[133] == 720) {
        // AppMap's terrain capture display quad, by its size: the game draws it with another program while the map slides
        // in or out (the terrain was squeezed into the 16:9 middle then), and the album's pictures with the settled map's
        // (they stretched as the album gave way to the map, #1551)
        m11 /= shape;
        map_chrome_frame = UINT64_MAX;
    } else if (tall_map && size >= 34 * 16 && g[132] == 1280 && g[133] == 720 &&
               (g_cur_fs_hash == UINT64_C(0x6da1591e7d7e6726) || g_cur_fs_hash == UINT64_C(0xdfddd20310007579) ||
                g_cur_fs_hash == UINT64_C(0xd1d87dfe0c81ad63) ||
                (g_cur_fs_hash == UINT64_C(0xc94630386244616e) && drw.capture_tex && drw.capture_tex->width == 1280))) {
        // The zoom's blurred picture (draw_'s Map zoom blur off), taken of the whole window: over the whole window, as the
        // terrain. In the 16:9 middle the map looked squeezed while it was up, as the map opened and after each zoom (#1551).
        // The last two: the zoom to the closest level, which fades its picture in through a dot mask and then shows it whole.
        m11 /= shape;
    }
    // The frame's refraction and the map shadow both end at the inner edges of the bezel.
    if (tall_map && (g_cur_fs_hash == UINT64_C(0xe91b1fb6e1eb920b) ||
        (g_cur_fs_hash == UINT64_C(0xd4fa32dabc35066c) && size >= 114 * 4 &&
         !g[23] && g[108] == 1500 && g[109] == 608 &&
         fabsf(g[112] - 1.0f / 352) < 1e-6f && fabsf(g[113] - 1.0f / 162) < 1e-6f)))
        m11 *= (720 / shape - 112) / 608;
    // The dimmed picture AppMap draws over the map to show something new (the Sheikah Sensor): 1280x720 panes, a blurred
    // capture of the whole window among them, over the whole window; and the shadow around it, a 1280x608 window's four
    // corners, to the frame's inner edges as the map's own. In the 16:9 middle a lighter strip was left at the top and the
    // bottom. (Not the panes that show the Hero's Path, 1280x720 as well: its lines are laid out as the map's icons, and
    // over the whole window they came out 1/shape as tall, off the roads Link had taken, #1957.)
    else if (tall_map && hud_kind() == UI_LAYOUT_MENU && !hero_path_draw() && size >= 34 * 16 && fabsf(m11 / shape - 2.74748f) < 0.001f &&
             g[16] == 1 && g[21] == 1 && !g[19] && !g[23]) {  // (m11: not one widened above)
        if (g[132] == 1280 && g[133] == 720 && g[134] == -640 && g[135] == 360) m11 /= shape;
        else if (g_cur_fs_hash == UINT64_C(0xd4fa32dabc35066c) && g[108] == 1280 && g[109] == 608 &&
                 hud_window_piece(1280, 608, g + 132))
            m11 *= (720 / shape - 112) / 608;
    }

    // BootUp's centered artwork covers a taller title view at uniform scale. Logos and menu panes keep their size.
    if (tall && framepace_title_ui() && g_cur_fs_hash == UINT64_C(0xd4fa32dabc35066c) &&
        size >= 34 * 16 && !g[19] && !g[23] &&
        g[132] == 1280 && g[133] == 720 && g[134] == -640 && g[135] == 360)
        m00 /= shape, m11 /= shape;
    // On a wider one all of the artwork's layers grow together: the sharp and the blurred picture, the figure in front and
    // the two halves of the shade behind the menu, each over half the screen's height. Stretched to the window's width,
    // or only some of them, they came apart (#98). They are what the start screen draws before its logo; the pages over it
    // (the added content's drawings, the blurred picture behind a menu) come after.
    if (!tall && framepace_title_ui() && size >= 34 * 16 && fabsf(m11 - 2.74748f) < 0.001f) {
        static uint64_t logo_frame = UINT64_MAX;
        uint64_t frame = renderer_present_count();
        if (output_title_logo(g[132], g[133])) logo_frame = frame;
        else if (logo_frame != frame && g[21] * g[133] >= 400) m00 *= shape, m11 *= shape;
    }
    // a 40-degree HUD layer's pane over the whole 16:9 width (a taller window: height) -> the 16:9 matrix
    float m11_flat = tall ? m11 / shape : m11, edge = tall ? shape : 1 / shape;
    if (size >= 34 * 16 && fabsf(m11_flat - 2.74748f) < 0.001f) {
        const float *mv = g + 16, *rc = g + 33 * 4;  // (view rows 4-6, rectangle)
        if (rc[0] > 0 && rc[1] > 0) {
            float lo = 1e9f, hi = -1e9f;
            for (int k = 0; k < 4; k++) {
                float x = (k & 1) * rc[0] + rc[2], y = rc[3] - (k >> 1) * rc[1];
                float vx = mv[0] * x + mv[1] * y + mv[3], vy = mv[4] * x + mv[5] * y + mv[7];
                float vz = mv[8] * x + mv[9] * y + mv[11];
                float w = -vz;  // (row 3 of the matrix: 0 0 -1 0)
                if (w <= 0) { lo = 1e9f; break; }
                float n = tall ? m11 * vy / w : m00 * vx / w;
                if (n < lo) lo = n;
                if (n > hi) hi = n;
            }
            // Only a pane about the screen's size: one much wider (the world map's picture, 1500 wide, scrolled inside
            // it; the map frame's 4660-wide strips) keeps the 16:9 layout, or its contents move ~shape x faster than
            // the icons drawn over them (#253).
            float over = edge * 1.05f + 0.01f;
            // Full-width panes slide between pause pages: keep their projection wide throughout the move, so test the
            // width, not the position.
            bool frame_end = !tall && hud_frame_end(g, mv, rc, m00, shape);
            // Map views keep their 16:9 coordinate space (cropped/centred at presentation in output_scale.c).
            // Stretching a scrollable pane here separates its pan/zoom from the icons and terrain over it.
            // On a wider window neither are the Slate's other pages: their frame ends at the 16:9 screen's sides, and their
            // background, stretched, went on past it with a seam, its lines of light spread wide, where the map has black
            // sides (#1707).
            bool stretched = false;
            if (lo < 1e8f && (tall ? lo <= -edge + 0.01f && hi >= edge - 0.01f && lo >= -over && hi <= over
                                    : (hi - lo >= 2 / shape - 0.02f && hi - lo <= 2 * over) || frame_end) &&
                !(tall ? framepace_map_ui() : framepace_slate_ui()) && !(hud_scope.kind & HUD_LIST_MASK)) {
                if (tall) m11 /= shape;
                else m00 *= shape;
                stretched = true;
            }
            if (stretched && !frame_end) drw.hud_cut = false;  // (a frame's ends: cut, see above)
            float clip_edge = tall_map ? 1 : edge;
            if (lo < 1e8f && (hi <= -clip_edge || lo >= clip_edge)) drw.hud_clip = true;  // (wholly off the view)
        }
    }
    // Pause chrome moves to the taller view's edges. Its window ends grow between the relocated strips.
    float pause_dy = 0, pause_stretch = 1, pause_center = 0;
    if (pause_edges && size >= 34 * 16 && fabsf(m11 / shape - 2.74748f) < 0.001f) {
        const float *mv = g + 16, *rc = g + 132;
        if (!mv[1] && !mv[4] && !mv[8] && !mv[9] && mv[11] < 0 && rc[0] > 0 && rc[1] > 0) {
            float y0 = m11 * (mv[5] * rc[3] + mv[7]) / -mv[11];
            float y1 = m11 * (mv[5] * (rc[3] - rc[1]) + mv[7]) / -mv[11];
            float center = (y0 + y1) / 2;
            bool full_window = fabsf(m00 * mv[0] * g[108] / mv[11]) >= 2;
            int part = full_window ? hud_pause_frame_part(g + 104, g[108], g[109], rc) : 0;
            // (a screen-wide window's pieces about the middle, the album's and the runes' window behind the pictures: the
            // window grows with the frame, #1551)
            float win_h = full_window && hud_window_piece(g[108], g[109], rc) ?
                          fabsf(m11 * mv[5] * g[109] / mv[11]) : 0, win_y = m11 * mv[7] / -mv[11];
            if (part == 2 && fabsf(y1 - y0) > 0.01f) {
                pause_stretch += 2 * (1 - shape) / fabsf(y1 - y0);
                pause_center = center;
            } else if (part) pause_dy = part * (1 - shape);
            else if (win_h > 0.01f && win_h < 2 * shape - 0.01f && fabsf(win_y) < 0.02f) {
                pause_stretch += 2 * (1 - shape) / win_h;
                pause_center = win_y;
            } else {
                float x0 = m00 * (mv[0] * rc[2] + mv[3]) / -mv[11], x1 = m00 * (mv[0] * (rc[2] + rc[0]) + mv[3]) / -mv[11];
                hud_pause_pane_place(fminf(x0, x1), fmaxf(x0, x1), fminf(y0, y1), fmaxf(y0, y1), shape, &pause_dy,
                                     &pause_stretch, &pause_center);
            }
        }
    }
    // Gameplay > HUD size: a pane of a 40-degree layer, and not one over about the whole screen (a fade, a picture)
    float hud_ax = 0, hud_ay = 0;
    bool hud_scale = false;
    float edge_dx = 0, edge_dy = hud_layout_dy(shape);
    if ((hud_s != 1 || hud_edge_active) && size >= 28 * 4 && fabsf((tall ? m11 / shape : m11) - 2.74748f) < 0.001f) {
        const float *mv = g + 16, *rc = g + 33 * 4;
        bool has_rect = size >= 34 * 16 && rc[0] > 0 && rc[1] > 0;
        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
        hud_scale = true;
        for (int k = 0; k < 4; k++) {
            float x = has_rect ? (k & 1) * rc[0] + rc[2] : 0, y = has_rect ? rc[3] - (k >> 1) * rc[1] : 0;
            float w = -(mv[8] * x + mv[9] * y + mv[11]);
            if (w <= 0) { hud_scale = false; break; }
            float nx = m00 * (mv[0] * x + mv[1] * y + mv[3]) / w, ny = m11 * (mv[4] * x + mv[5] * y + mv[7]) / w;
            x0 = fminf(x0, nx), x1 = fmaxf(x1, nx), y0 = fminf(y0, ny), y1 = fmaxf(y1, ny);
        }
        // (a HUD part kept whole is no such pane at any size: the minimap's static, #1839)
        if (!(hud_scope.kind & HUD_GROUP) && (x1 - x0 >= 1.8f * edge_x || y1 - y0 >= 1.8f * edge_y)) hud_scale = false;
        if (hud_context_native(shape, (x0 + x1) / 2, (y0 + y1) / 2, edge_x, edge_y)) hud_scale = false;
        float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
        if (hud_scale) {  // (a quick menu's bar: HUD size keeps its middle at the game's size, HUD at edges the bar)
            hud_ax = hud_anchor_now(cx, edge_x, 0);
            hud_ay = hud_anchor_now(cy, edge_y, 1);
            if ((!world_3d || hud_screen_pane) && hud_edge_active && hud_edge_moves(edge_mode, cy, edge_y) &&
                !(hud_quick && hud_quick_bar(cx, cy, edge_x, edge_y)) && !hud_shop_pane(mv[3], mv[7])) {
                edge_dx = hud_edge_dx(hud_ax, edge_x, shape);
                edge_dy = hud_edge_dy(hud_ay, edge_y, shape);
            }
            hud_scale = hud_s != 1 && !(hud_quick && hud_quick_keeps(cx, cy, edge_x, edge_y));
        }
    }
    if (tall_map && size >= 28 * 4 && ((map_chrome && fabsf(g[23]) > 200) ||
        (g_cur_fs_hash == UINT64_C(0xd4fa32dabc35066c) && fabsf(g[23]) == 360 && (!g[19] || (size >= 34 * 16 && g[132] >= 1280)))))
        edge_dy = copysignf(1 - shape, g[23]);  // frame chrome and AppMap's black edge strips
    bool world_pos = world_3d && size >= 28 * 4 && shape != 1 && fabsf((tall ? m11 / shape : m11) - 2.74748f) < 0.001f;
    if (m00 == g[0] && m11 == g[5] && !hud_scale && edge_dx == 0 && edge_dy == 0 && pause_dy == 0 && pause_stretch == 1 && !world_pos &&
        !capture_crop) return false;
    static float buf[0x10000 / 4];
    uint64_t n = size > sizeof buf ? sizeof buf : size;
    memcpy(buf, g, n);
    buf[0] = m00, buf[5] = m11;
    // (u = c3 row 7 . (s, t, 0, 1) while no texture projection is on, c3 word 136: the target's middle 1/shape)
    if (capture_crop && !((const uint32_t *)buf)[136]) {
        for (int k = 28; k < 31; k++) buf[k] /= shape;
        buf[31] = 0.5f + (buf[31] - 0.5f) / shape;
    }
    if (world_pos) {
        // (a speech bubble or a marker: only the point back where the game projects it, not the pane's offset off it as well,
        // which put a bubble 2x as far off its speaker on a 32:9 window and the extra stamina wheels by the hearts at the
        // window's side: the offset narrows with the rest of the HUD, #1479). The stamina wheel over Link: all its pieces
        // keep the wheel's offset (ui_layout.c sends that one for each), so its rings stay together and it stays by Link's
        // head, #1552. The extra wheels keep their offset whole: beside the sword icon all of their place, next to the
        // wheel while Link sprints the wheel's offset plus their gap. The other markers widen whole, as before.
        float own = shape > 1 && ((hud_scope.kind & HUD_BUBBLES) || ((hud_scope.kind & HUD_MARKERS) && marker_on_screen)) ?
                    hypotf(buf[16 + 0], buf[16 + 4]) * marker_pane_x : 0;
        if (shape > 1) buf[16 + 3] = (buf[16 + 3] - own) * shape + own;
        // (not the extra wheels beside the sword icon on a taller window: HUD at edges takes them up with the icon, and
        // raised again here they sat on the hearts at 4:3, #1479)
        else if (!hud_screen_pane) {
            float own_y = hud_scope.kind & HUD_BUBBLES ? hypotf(buf[16 + 0], buf[16 + 4]) * marker_pane_y : 0;
            buf[16 + 7] = (buf[16 + 7] - own_y) / shape + own_y;
            bubble_anchor_y = buf[5] * (buf[16 + 7] - own_y) / -buf[16 + 11];
        }
        if ((hud_scope.kind & HUD_BUBBLES) && buf[16 + 11] < 0) {  // (the speaker's point on the window, for the text)
            bubble_anchor_x = buf[0] * (buf[16 + 3] - own) / -buf[16 + 11];
            bubble_anchor_set = true;
        }
    }
    if (hud_scale) hud_scale_view(buf + 16, hud_s, m00, m11, hud_ax, hud_ay);
    if (edge_dx != 0) hud_edge_view_x(buf + 16, m00, edge_dx);
    if (edge_dy != 0) hud_edge_view(buf + 16, m11, edge_dy);
    if (pause_stretch != 1) {
        float *v = buf + 16;
        for (int k = 0; k < 4; k++)
            v[4 + k] = pause_stretch * v[4 + k] - (1 - pause_stretch) * pause_center / m11 * v[8 + k];
    }
    if (pause_dy != 0) hud_edge_view(buf + 16, m11, pause_dy);
    *out = ubo_span(vk_transient_copy(buf, n, 256), n);
    return true;
}

// Gameplay > Mirrored world: the scene is flipped (scene_post), the HUD isn't; what it draws over the world, the map or the
// minimap goes to its mirrored place here, before hud_patch_at lays the HUD out for the window's shape, HUD size and HUD
// at edges as it does any other. False: not such a draw.
//   - a marker (HUD_MIRROR, ui_layout.c ui_mirror_marker), moved whole, its text and pictures unflipped. The world map's
//     (HUD_MAP) about its terrain's middle, only over a terrain flipped this frame; the minimap's (HUD_MINIMAP) about
//     its centre, over its capture flipped (minimap_mirror_capture): that centre is the capture's own quad's pane's x.
//     Never the terrain's own quad. Link's arrow (HUD_FLIP) is flipped too, to point the way he faces on the flipped map; the
//     north mark (HUD_TURN) turns the other way, its letter unflipped;
//   - what people say over their heads (Message3D_00) and the stamina wheel over Link: the point the game projects them to
//     is in their view, not in a pane's place. It is mirrored, each pane keeping its own offset off it (the extra wheels
//     beside the sword icon are that offset alone, and stay). A bubble's text follows its box's point;
//   - the stamps on the map and the minimap: a 2D transform straight to clip space (hud_patch_at), its x row negated;
//   - the Hero's Path: its lines are one picture as large as the screen, flipped as the terrain under it.
static bool hud_mirror_patch(const float *g, uint64_t size, float *m) {
    TexBackend *tb = st.rt.ncolor && st.rt.color[0] ? (TexBackend *)st.rt.color[0]->backend : NULL;
    if (size < 64 || !tb || tb->rs_group != RS_OUT) return false;
    uint64_t frame = renderer_present_count();
    bool view = size >= 28 * 4 && g[0] > 0 && g[5] > 0 && g[14] == -1 && !g[15] && isfinite(g[19]) && g[27] < 0;
    // (a text in a pane turned one way inside another turned back, as the letter of Link's button at the map's edge, comes
    // with a trace of the turns)
    bool text = g[0] > 0 && g[5] != 0 && g[14] == -1 && g[15] > 0 && fabsf(g[1]) < 1e-4f * g[0] && !g[2] && !g[12] && !g[13];
    if (minimap_terrain_draw && view)
        minimap_centre = g[19], minimap_centre_clip = HUD_M00 * g[19] / -g[27], minimap_centre_frame = frame;
    // The world map's terrain: flipped about its own middle, as it is drawn. By its draw alone, not by the screens' state:
    // a tower's scene shows the map with no menu up, and the map slides in before the menu says it is there (#1936).
    if (map_terrain_draw && view) {
        map_centre = g[19], map_centre_clip = HUD_M00 * g[19] / -g[27], map_mirrored_frame = frame;
        memcpy(m, g, size > 0x10000 ? 0x10000 : size);
        for (int k = 16; k < 19; k++) m[k] = -g[k];
        return true;
    }
    bool full_map = map_mirrored_frame == frame || framepace_map_ui(), minimap = !full_map && (hud_scope.kind & HUD_MINIMAP);
    bool map_flipped = map_mirrored_frame == frame && !map_terrain_draw;
    // (the north mark is drawn before the capture: the frame before's centre)
    bool minimap_flipped = minimap && !minimap_terrain_draw &&
                           (minimap_centre_frame == frame || ((hud_scope.kind & HUD_TURN) && minimap_centre_frame + 1 == frame));
    float own = hypotf(g[16 + 0], g[16 + 4]) * marker_pane_x;  // (a pane's offset off the point: hud_patch_at)
    static float bubble_x;  // (the last bubble's mirrored point, in the 16:9 screen's clip space, for its text)
    static uint64_t bubble_frame = UINT64_MAX;
    uint64_t n = size > 0x10000 ? 0x10000 : size;
    if ((map_flipped || minimap_flipped) && g[4] && fabsf(g[4]) < 1 && !g[5] && !g[6] && !g[8] && g[9] > 0 && g[9] < 1 && !g[10] &&
        !g[12] && !g[13] && !g[14] && g[15] == -1 && g[4] > 0) {
        memcpy(m, g, n);
        m[4] = -g[4], m[7] = 2 * (minimap ? minimap_centre_clip : map_centre_clip) - g[7];
        return true;
    }
    if (!view && !text) return false;
    if (view && map_flipped && hero_path_draw()) {
        memcpy(m, g, n);
        for (int k = 16; k < 19; k++) m[k] = -g[k];
        m[16 + 3] = 2 * map_centre - g[16 + 3];
        return true;
    }
    bool bubble = (hud_scope.kind & HUD_BUBBLES) != 0;
    if (bubble || ((hud_scope.kind & HUD_MARKERS) && marker_on_screen)) {
        if (text && (!bubble || bubble_frame != frame)) return false;
        memcpy(m, g, n);
        if (text) { m[3] += 2 * bubble_x * g[15]; return true; }
        m[16 + 3] = 2 * own - g[16 + 3];
        if (bubble) bubble_x = HUD_M00 * (m[16 + 3] - own) / -g[27], bubble_frame = frame;
        return true;
    }
    if (!(hud_scope.kind & HUD_MIRROR) || ((hud_scope.kind & HUD_MAP) && !map_flipped) || (minimap && !minimap_flipped)) return false;
    float centre = minimap ? minimap_centre : (hud_scope.kind & HUD_MAP) ? map_centre : 0, dx = hud_mirror_dx(hud_mirror_anchor - centre);
    memcpy(m, g, n);
    if (text) hud_mirror_matrix(m, dx);
    else if (hud_scope.kind & HUD_TURN) hud_mirror_turn(m + 16, centre);
    else if (hud_scope.kind & HUD_FLIP) {
        for (int k = 16; k < 19; k++) m[k] = -g[k];
        m[16 + 3] = 2 * centre - g[16 + 3];
    } else hud_mirror_view(m + 16, dx);
    return true;
}

// A layer's 16:9 projection the game made while the window had another shape, widened to that one (rt_persp), and kept
// since: the HUD and the menus came out narrower or lower than the screen once the window or Fill wide screens changed
// in play, and the blurred picture behind the quick menus showed over the world (#1849). Back to 16:9 in m, before
// hud_patch_at. The layer's text (its projection and place combined) goes with it: only while such panes are drawn, as
// a text the game stretches passes through other shapes by itself.
static bool hud_unwiden(const float *g, uint64_t size, float *m) {
    static uint64_t stale_frame = UINT64_MAX;  // (the last presented frame with such a pane)
    TexBackend *tb = st.rt.ncolor && st.rt.color[0] ? (TexBackend *)st.rt.color[0]->backend : NULL;
    if (!tb || tb->rs_group != RS_OUT) return false;
    if (size < 64 || !(g[0] > 0 && g[5] != 0 && g[14] == -1) || g[1] || g[2] || g[4] || g[6] || g[8] || g[9] || g[12] || g[13])
        return false;
    bool text = g[15] > 0;
    if (!text && (g[5] < 0 || g[3] || g[7] || g[15])) return false;
    float made = fabsf(g[5]) / g[0] * 9 / 16;
    if (fabsf(made - 1) < 0.002f || fabsf(made - output_view_shape()) < 0.002f * fmaxf(made, 1)) return false;
    float was = output_view_shape_was(made);
    uint64_t frame = renderer_present_count();
    if (!was || (text && (stale_frame == UINT64_MAX || frame > stale_frame + 1))) return false;
    if (!text) stale_frame = frame;
    if (m != g) memcpy(m, g, size);
    for (int k = 0; k < 4; k++)  // (the whole row: a text's place too)
        if (was > 1) m[k] *= was;
        else m[4 + k] /= was;
    return true;
}

static bool hud_patch(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    static float m[0x10000 / 4];
    uint64_t n = size > sizeof m ? sizeof m : size;
    bool mirrored = rt_mirror() && hud_mirror_patch((const float *)(uintptr_t)addr, size, m);
    bool unwidened = hud_unwiden(mirrored ? m : (const float *)(uintptr_t)addr, n, m);
    if (!mirrored && !unwidened) return hud_patch_at(addr, size, out);
    size = n;
    if (!hud_patch_at((uint64_t)(uintptr_t)m, size, out)) *out = ubo_span(vk_transient_copy(m, size, 256), size);
    return true;
}

// Video > Game's FXAA off. BOTW's FXAA (3.11, console) is its scene -> final image composite shader (scene_composite):
// four diagonal luma taps around the centre, then two or four along the edge. It filters only where the local luma
// range exceeds max(luma max x c[3].x, c[3].y) of its constant buffer 3 (FXAA's edge threshold and its minimum);
// elsewhere it gives the centre sample, a plain bilinear composite. Both thresholds out of reach turn it into that
// everywhere. The pause menu's composite uses FXAA 3.11's quality version instead (the edge search along the edge),
// with the same early exit on the same two constants. The shaders by their [draw] fs hash (game 1.9.0).
static bool fxaa_shader(uint64_t fs_hash) {
    return fs_hash == 0x058188a1db3e22e9ull  // in play: console FXAA
        || fs_hash == 0x0a849327680eee9full; // the pause menu: quality FXAA
}
static bool fxaa_patch(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    if (size < 0x40) return false;
    static float buf[0x10000 / 4];
    uint64_t n = size > sizeof buf ? sizeof buf : size;
    memcpy(buf, (const void *)(uintptr_t)addr, n);
    buf[0x30 / 4] = buf[0x34 / 4] = 1e30f;
    *out = ubo_span(vk_transient_copy(buf, n, 256), n);
    return true;
}


// Ahead of a draw's preparation (cpuopts bit 64): the copy-table slot of every constant buffer the stage reads, asked for
// at once. Each was read cold, one after the other, when its buffer's turn came (guest_copy: 0.36 ms a frame of the
// queue thread, almost all of it on that first read), and the ranges are known as soon as the draw is: the stage's
// binds came before it. A hint only: a wrong guess (a buffer read in place, a patched one) costs a line, never a result.
static inline void cbuf_prefetch(int stage, const ShaderInfo *si) {
    for (uint32_t m = si->cbuf_mask >> 3; m; m &= m - 1) {  // (cbuf k is bound slot k - 3)
        int i = __builtin_ctz(m);
        if (i >= 18) break;
        Range r = st.ubuf[stage][i];
        if (!r.addr) continue;
        uint64_t size = cbuf_copy_size(si, i + 3, r);
        if (size > UINT32_MAX) continue;
        uint32_t si_ = gcopy_slot(r.addr, size);
        if (OPT_ON(GCOPY_TAGS)) { __builtin_prefetch(&gcopy_tag[si_], 0); continue; }  // (opt gcopy_tags: its one line)
        GCopyLine *set = gcopy_line[si_];
        for (int w = 0; w < GCOPY_WAYS; w++) __builtin_prefetch(&set[w], 1);
    }
}

// The in-place and patched constant buffers a draw binds (exec_desc.c cbuf_info), in the order the patches apply.
bool vk_exec_cbuf_patch(int stage, int k, uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    if (stage == 1 && k == 3 && drw.fxaa_off && fxaa_patch(addr, size, out)) return true;  // (see fxaa_patch)
    if (gw_ubo_direct(addr, size, out)) return true;  // (written by a storing shader: read in place, see gw_note)
    if (stage == 1 && drw.sdw_fix.s > 1 && sdw_patch(addr, size, out)) return true;  // (texel size: see drw.sdw_fix)
    if (stage == 0 && drw.up_fix.sx > 0 && up_patch(addr, size, out)) return true;  // (drw.up_fix: texel grid)
    if (stage == 1 && drw.up_fix.sx > 0 && up_patch_frag(addr, size, out)) return true;  // (drw.up_fix: texel step)
    if (stage == 0 && k == 3 && hud_patch(addr, size, out)) return true;  // (a 16:9 HUD layer: see hud_patch)
    return false;
}

static struct CsEnt { uint64_t addr; void *cp; } *g_cs_tab;  // (compute program table: compute_program)
static uint32_t g_cs_cap, g_cs_n;

// In-place reboot (device.c backend_reset; GPU idle): drop what is keyed by guest addresses - programs by code
// address (the old Prog / Pipe objects are leaked, so pipeline keys holding their pointers can't collide), compute
// programs, shared copies - and the heap import: its pages are replaced (re-imported on first use).
static struct {
    const ShaderInfo *fi;
    uint64_t tex_gen, rt_gen, frame;
    const void *tpool, *spool;
    uint32_t view_gen, tpool_gen, sampler_gen;
    uint8_t blend;
    float bias;
    bool valid;
    uint32_t sdw_gw, sdw_gh;
    float sdw_s;
} fii_memo;

void vk_exec_reset(void) {
    vk_mem_reset();
    uub_lo = ~0ull;
    uub_hi = 0;
    memset(uub_blocks, 0, sizeof uub_blocks);
    vk_exec_desc_reset();
    fii_memo.valid = false;
    hud_event_dialogue = false;
    hud_scope = (HudScope){0};
    hud_frame = UINT64_MAX; hud_quick_ns = 0; hud_quick = false;
    map_background_target = NULL;
    map_background_frame = map_background_main_frame = UINT64_MAX;
    map_chrome_frame = UINT64_MAX;
    map_mirrored_frame = UINT64_MAX;
    minimap_capture = NULL;
    memset(map_blur_written, 0, sizeof map_blur_written);
    minimap_capture_addr = 0, minimap_centre_frame = UINT64_MAX;
    minimap_capture_flipped = minimap_terrain_draw = map_terrain_draw = false;
    oq_counting = false;
    oq_nrun = oq_nreports = 0;  // (pending reports pointed at the old boot's memory)
    if (prog_tab) memset(prog_tab, 0, prog_cap * sizeof *prog_tab);  // (the grown capacity is kept for the next boot)
    if (pipe_tab) memset(pipe_tab, 0, pipe_cap * sizeof *pipe_tab);
    prog_n = pipe_n = 0;
    memset(prog_memo, 0, sizeof prog_memo);
    memset(dmemo.pipe, 0, sizeof dmemo.pipe);
    key_gen++;
    prog_key_gen++;
    if (g_cs_tab) memset(g_cs_tab, 0, g_cs_cap * sizeof *g_cs_tab);
    g_cs_n = 0;
    last_display_drawn = NULL;
    scene_depth = NULL;
    memset(scene_depths, 0, sizeof scene_depths);
    scene_up.t = NULL;
    st_defaults();
}

// The 3D scene upscaled / sharpened for this draw (scene_post): sampled instead of the scene texture, at its scale.
static void scene_post(Prog *pr, CmdRec *r);
static void hdr_make_tonemap_prog(Prog *pr);
static Prog *scene_look(Prog *pr);
// Video > Bloom as the tonemap's draw needs it: with a look, no value the game's own shader could do
static inline int scene_bloom(void) { return vk_look_on() ? -1 : g_settings.bloom; }
static void save_view_png(TexBackend *b, VkImageView src, const char *path);
static void fg_draw(Prog *pr, CmdRec *r);  // (frame generation, below: the camera, the depth, the HUD-less image)
static void fg_before_draw(void);
static void album_before_draw(Prog *pr, CmdRec *r);
static bool fg_hud_draw(void);
static bool freecam_hud_drop(Prog *pr, CmdRec *r);

// SAVAGEWIND_ANISO_ALL=<presented frame>: from then on every texture takes Video > Anisotropic filtering's override,
// as before texture_info left some out (same-view A/B in one run)
static bool aniso_all(void) {
    static long long at = -1;
    if (at < 0) at = getenv("SAVAGEWIND_ANISO_ALL") ? atoll(getenv("SAVAGEWIND_ANISO_ALL")) : 0;
    return at && renderer_present_count() >= (uint64_t)at;
}

// Texture LOD bias for the jittered scene (TAA, FSR 3: set by scene_post): log2(render size / output size) - 1, the
// temporal pass resolving the detail a lower mip level would have averaged away (AMD's guidance for temporal
// upscalers; -1 at the scene's own size, -1.58 at FSR 3 Quality). The game's own textures (uploaded, not drawn:
// materials, terrain, foliage) in the fragment stage of the passes that get the motion target only. Not what the GPU
// draws or computes: the deferred lighting in those passes reads mip chains the game made itself (the scene's
// luminance for the exposure, probes) at exact levels, and a level off there lit every surface white. Nor the vertex
// stage's terrain and grass lookups, shadows, the HUD.
static float scene_mip_bias;
static void texture_info_(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]);
// The whole answer for a texture handle, kept for the rest of the frame: a draw's textures are mostly the last draws'
// (materials, the G-buffer), and each lookup hashed its view, probed the view memo and the sampler table (~5 % of the
// render thread at Rito). Not for depth-compare textures (their shadow copies and depth twins come and go within a
// frame), nor while this draw has feedback copies or a scene composite in play; a view that may have been destroyed
// bumps vk_view_gen, which drops them all. SAVAGEWIND_VK_NO_TEX_MEMO=1: off, with the view memo.
// Ahead of texture_info (cpuopts bit 64), which meets a texture's pool entry, the texture and its backend as three loads
// that each wait for the one before, for every texture of every draw (the line of its guard was 0.25 ms a frame of the
// queue thread in a profile capture). level 0: the pool entries of the stage's textures, all asked for at once; level 1,
// once they are there: the textures they point to. Hints only.
static inline void tex_prefetch(int stage, const ShaderInfo *si, int level) {
    int n = si->ntex < 64 ? si->ntex : 64;
    for (int i = 0; i < n; i++) {
        int slot = ((int)si->tex[i].handle_offset - 0x20) / 8;
        uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
        uint32_t tic = h & 0xFFFFF;
        if (!st.tpool || tic >= (uint32_t)st.tpool->count) continue;
        NvnTexEntry *te = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (level == 0) __builtin_prefetch(te);
        else if (te->tex) __builtin_prefetch(te->tex);
    }
}

// texture_info's memos: what a texture handle resolved to this frame (info), and the view of a texture object for a
// lookup type (view). Both are keyed by generations and the frame, see where they are read.
static struct {
    struct {
        uint64_t h, frame;
        const void *tpool, *spool, *tex;
        NvnTextureView view;
        uint8_t has_view;
        uint32_t gen, sampler_gen;
        uint8_t type, stage, blend, valid;
        float bias, sc[2];
        uint32_t wh[2];
        VkDescriptorImageInfo ii;
    } info[2048];
    struct { NvnTexture *tex; uint64_t vh, frame; uint32_t gen; uint8_t type, has_view; VkImageView view; } view[1024];
} texmemo;
void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    ShaderTexture *st_ = &si->tex[i];
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    extern uint32_t vk_view_gen;
    extern uint64_t vk_frame_counter(void);
    static int nomemo = -1;
    if (nomemo < 0) nomemo = getenv("SAVAGEWIND_VK_NO_TEX_MEMO") != NULL;
    const NvnTexEntry *te = bound_texture_entry(h);
    TexBackend *tb = te && te->tex ? (TexBackend *)te->tex->backend : NULL;
    if (nomemo || !h || !te || !te->tex || st_->shadow || fbk.n || scene_up.t || (tb && tb->in_feedback_layout)) {
        texture_info_(stage, si, i, out, sc, wh);
        return;
    }
    uint8_t blend = st.color_state[0] & 1;
    float bias = stage == 1 && ps.mvec >= 0 && rt_jitter_on() ? scene_mip_bias : 0;  // (the material bias, if it is one)
    uint64_t frame = vk_frame_counter();
    uint32_t sampler_gen = st.spool ? __atomic_load_n(&st.spool->sampler_gen, __ATOMIC_ACQUIRE) : 0;
    uint32_t k = (uint32_t)(h * 0x9E3779B97F4A7C15ull >> 53) ^ ((uint32_t)st_->type << 3) ^ ((uint32_t)stage << 7) ^ blend;
    k &= 2047;
    __typeof__(texmemo.info[0]) *e = &texmemo.info[k];
    if (e->valid && e->h == h && e->frame == frame && e->gen == vk_view_gen && e->tpool == st.tpool && e->spool == st.spool && e->sampler_gen == sampler_gen &&
        e->type == st_->type && e->stage == stage && e->blend == blend && e->bias == bias && e->tex == te->tex &&
        e->has_view == te->has_view && (!te->has_view || !memcmp(&e->view, &te->view, sizeof te->view))) {
        *out = e->ii;
        sc[0] = e->sc[0], sc[1] = e->sc[1], wh[0] = e->wh[0], wh[1] = e->wh[1];
        return;
    }
    texture_info_(stage, si, i, out, sc, wh);
    *e = (__typeof__(*e)){.h = h, .frame = frame, .tpool = st.tpool, .spool = st.spool, .tex = te->tex, .view = te->view,
                          .has_view = te->has_view, .gen = vk_view_gen, .sampler_gen = sampler_gen, .type = (uint8_t)st_->type,
                          .stage = (uint8_t)stage, .blend = blend, .valid = 1, .bias = bias, .sc = {sc[0], sc[1]},
                          .wh = {wh[0], wh[1]}, .ii = *out};
}

static void texture_info_(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    ShaderTexture *st_ = &si->tex[i];
    int slot = ((int)st_->handle_offset - 0x20) / 8;  // 64-bit handles from offset 0x20
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
    uint32_t tsc = (uint32_t)(h >> 20) & 0xFFF;
    // (vk_sampler's Video > Anisotropic filtering: not for textures with one mip level - the render targets BOTW reads
    // back - nor in blended draws - particles, effects, decals - whose quads' square edges it brought out)
    bool all = aniso_all(), aniso_ok = all || !(st.color_state[0] & 1), material = false, text_sheet = false, menu_tex = false;
    bool glyph_sheet = false;
    uint32_t tex_format = 0;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    const NvnTexEntry *e = bound_texture_entry(h);
    if (e) {
        NvnTexture *et = e->tex;  // (a finalized one too: textures.c gives it the image of its memory and shape)
        if (et) {
            tex_format = et->format;
            aniso_ok = aniso_ok && (all || (e->has_view && (e->view.setmask & 1) ? e->view.num_levels : et->levels) > 1);
            // Per-frame memo: ~2400 lookups per overworld frame recomputed the view (format / range math, cache
            // probe). The first lookup of a frame still runs vk_view (upload check); a view that may have been
            // destroyed (eviction, image re-created) bumps vk_view_gen. SAVAGEWIND_VK_NO_TEX_MEMO=1 disables.
            extern uint32_t vk_view_gen;
            extern uint64_t vk_frame_counter(void);
            static int nomemo = -1;
            if (nomemo < 0) nomemo = getenv("SAVAGEWIND_VK_NO_TEX_MEMO") != NULL;
            uint64_t vh = e->has_view ? hash_words(0, &e->view, sizeof e->view) : 0, frame = vk_frame_counter();
            uint32_t ms = (uint32_t)((((uintptr_t)et >> 4) ^ vh ^ (uint64_t)st_->type * 0x9E3779B97F4A7C15ull) & 1023);
            if (!nomemo && texmemo.view[ms].tex == et && texmemo.view[ms].vh == vh && texmemo.view[ms].frame == frame && texmemo.view[ms].gen == vk_view_gen &&
                texmemo.view[ms].type == st_->type && texmemo.view[ms].has_view == e->has_view) {
                view = texmemo.view[ms].view;
            } else {
                view = vk_view(et, &e->view, e->has_view, false, st_->type);
                texmemo.view[ms].tex = et; texmemo.view[ms].vh = vh; texmemo.view[ms].frame = frame; texmemo.view[ms].gen = vk_view_gen;
                texmemo.view[ms].type = (uint8_t)st_->type; texmemo.view[ms].has_view = e->has_view; texmemo.view[ms].view = view;
            }
            renderer_texture_scale(et, &sc[0], &sc[1]);
            material = et->backend && !((TexBackend *)et->backend)->gpu_owned;
            text_sheet = et->backend && ((TexBackend *)et->backend)->text_scale;
            menu_tex = text_sheet && ((TexBackend *)et->backend)->menu_tex;
            glyph_sheet = et->backend && ((TexBackend *)et->backend)->glyph_scale;
            if (et == scene_up.t && stage == 1) {  // (with the texture's own swizzle: BOTW draws its weapon wheel's
                // blurred capture of the scene, whose alpha is 0, with alpha forced to 1)
                view = vk_image_view(scene_up.img, VK_IMAGE_VIEW_TYPE_2D, scene_up.img->format, 0, 1, 0, 1,
                                     vk_sample_swizzle(et, e->has_view ? &e->view : NULL), VK_IMAGE_ASPECT_COLOR_BIT);
                sc[0] = scene_up.sx; sc[1] = scene_up.sy;
            }
            wh[0] = et->width; wh[1] = et->height;
            // (a target of this pass that loops, g_vk.feedback_layout: its own image, not one of the copies below)
            if (et->backend && ((TexBackend *)et->backend)->in_feedback_layout && et != scene_up.t)
                layout = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
            for (int k = 0; k < fbk.n; k++)
                if (et == fbk.tex[k] && fbk.any_type[k]) view = fbk.view[k], layout = VK_IMAGE_LAYOUT_GENERAL;
                else if (et == fbk.tex[k] && (st_->type == TEXTYPE_2D || st_->type == TEXTYPE_2D_ARRAY)) {
                    view = fbk.view[k];
                    layout = VK_IMAGE_LAYOUT_GENERAL;
                    if (st_->type == TEXTYPE_2D_ARRAY) view = vk_dummy_view(TEXTYPE_2D_ARRAY);  // (2D snapshot as array: rare)
                }
            // (the copy's readers: the cascades; with opt shadow_lowres_copy not those of a small pass, whose reads of the
            // big cascades missed the caches: BOTW's 200x112 pass took 0.1 ms with Console shadows, 0.4-0.6 with High)
            bool lowres = OPT_ON(SHADOW_LOWRES_COPY) && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->width <= 400;
            NvnTexture *cascades = st_->shadow && !lowres ? shadow_copy_source(et) : NULL;
            if (cascades) {
                VkImageView v = vk_view(cascades, &e->view, e->has_view, false, st_->type);
                if (v) view = v, layout = VK_IMAGE_LAYOUT_GENERAL;
            }
            TexBackend *eb = (TexBackend *)et->backend;
            if (st_->shadow && !cascades && view && eb && !(e->has_view && (e->view.setmask & 3))) {
                VkImageView v = depth_twin_sample(eb, st_->type, stage == 5 && !vk_is_shadow_copy(et));  // (its depth twin)
                if (v) view = v, layout = VK_IMAGE_LAYOUT_GENERAL;
            }
        }
    }
    float bias = material && stage == 1 && ps.mvec >= 0 && rt_jitter_on() ? scene_mip_bias : 0;
    if (h && st.spool && tsc < (uint32_t)st.spool->count) {
        NvnSamplerDesc *sd = &((NvnSamplerDesc *)st.spool->entries)[tsc];
        // (Texture sharpness: the game's own textures only, not cube maps - read by level for reflections, #1357)
        // (and the one-channel BC4 masks and two-channel BC5 normal maps take neither it nor Anisotropic filtering:
        // they are data for the lighting, not detail to see. Kept sharp at an angle, every bump of a normal map and
        // every texel of a wetness / roughness mask became its own highlight on rain-wet stone, a field of specks at
        // the sides of the view, gone with anisotropy off (#1335). SAVAGEWIND_SHARP_MASKS=1: as the other textures)
        static int sharp_masks = -1;
        if (sharp_masks < 0) sharp_masks = getenv("SAVAGEWIND_SHARP_MASKS") != NULL;
        // (Not in blended draws: there a BC4 is the shape of a particle - the rain's splashes on walls, grass and Link -
        // that lost Texture sharpness faded to nothing at 100% render scale, #1335; blended draws take no anisotropy)
        bool mask = !sharp_masks && !(st.color_state[0] & 1) && tex_format >= 0x49 && tex_format <= 0x4C;  // (BC4, BC5)
        bool user = material && !mask && st_->type != TEXTYPE_CUBE && st_->type != TEXTYPE_CUBE_ARRAY;
        smp = vk_sampler(sd, aniso_ok && !mask, user ? vk_user_lod_bias(sd) : 0, bias);
    }
    if (menu_tex && h && st.spool && tsc < (uint32_t)st.spool->count) {
        // Sharper menus: the game's own sampler, as some of these textures tile, but filtering between the mip levels
        // the enlarged image has and the game doesn't know of
        NvnSamplerDesc d = ((NvnSamplerDesc *)st.spool->entries)[tsc];
        d.min_filter = 5, d.lod_min = 0, d.lod_max = 16;
        smp = vk_sampler(&d, false, 0, 0);
    } else if (text_sheet) smp = vk_text_sampler();
    else if (glyph_sheet) smp = vk_glyph_sampler();
    if (!view) view = vk_dummy_view(st_->type), layout = VK_IMAGE_LAYOUT_GENERAL;
    if (!smp) smp = vk_default_sampler(true);
    *out = (VkDescriptorImageInfo){smp, view, layout};
}


// Writes the descriptor set of one stage (exec_desc.c: vk_exec_stage_set).
static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                 uint32_t *dyn, int *ndyn) {
    return vk_exec_stage_set(p->binds, p->set_idx[set], p->set_n[set], p->has_rscale[set], p->has_tint[set], layout,
                             stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
}

// STAGE_REUSE_TEST_BEGIN
// A fragment material can outlive the vertex program paired with it. Keep only
// snapshots in the current submission, with the same write and pool generations.
static __attribute__((noinline)) VkDescriptorSet stage_set_reuse_on(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage,
                                 ShaderInfo *si, const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy,
                                 uint32_t gz, const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, int *ndyn) {
    int opts = stage_reuse_mode();
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_VK_NO_SET_CACHE") != NULL;
    atomic_fetch_add_explicit(&stage_reuse_calls, 1, memory_order_relaxed);
    if (!opts || off || stage != 1 || set != 1 || !p->reuse_stage[1] || si->uses_gmem || si->writes_gmem ||
        si->ntex < 0 || si->ntex > 64 || !pre_ii || !rscale_row0 || !tint || !st.program ||
        drw.sdw_fix.s > 1 || drw.up_fix.sx > 0 || drw.fxaa_off)
        return stage_set(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
    atomic_fetch_add_explicit(&stage_reuse_eligible, 1, memory_order_relaxed);
    static struct {
        const Prog *p;
        const ShaderInfo *si;
        const NvnProgram *program;
        VkDescriptorSetLayout layout;
        uint64_t seq, sets, guest, serial, gpu, code;
        uint32_t const_offset, const_size, mask;
        int opts, ntex;
        Range ubuf[18], sbuf[16];
        float row[4], tint[8], scales[64][2];
        VkDescriptorImageInfo images[64];
        VkDescriptorSet descriptor;
        uint32_t offsets[32];
        int n;
    } entries[16];
    unsigned slot = opts == 1 ? 0 : (unsigned)(((uintptr_t)si >> 4) ^ ((uintptr_t)si >> 12)) & 15;
    __typeof__(entries[0]) *last = &entries[slot];
    uint64_t seq = vk_pending_seq(), guest = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    uint32_t mask = p->reuse_mask[1];
    NvnShaderStage *ss = &st.program->stages[1];
    bool same = last->si == si && last->layout == layout && last->seq == seq && last->sets == setc_gen &&
        last->guest == guest && last->serial == uub_serial && last->gpu == gw_gen && last->opts == opts &&
        last->mask == mask && last->ntex == si->ntex &&
        !memcmp(last->row, rscale_row0, sizeof last->row) && !memcmp(last->tint, tint, sizeof last->tint) &&
        !memcmp(last->images, pre_ii, sizeof *pre_ii * si->ntex) &&
        !memcmp(last->scales, drw.tex_sc[1], sizeof last->scales[0] * si->ntex);
    if (same && opts == 1)
        same = last->p == p && last->program == st.program &&
            !memcmp(last->ubuf, st.ubuf[1], sizeof last->ubuf) && !memcmp(last->sbuf, st.sbuf[1], sizeof last->sbuf);
    if (same && opts == 2) {
        // c0 holds storage-buffer addresses; c1 comes from this code blob.
        if (mask & 1) same = !memcmp(last->sbuf, st.sbuf[1], sizeof last->sbuf);
        if (same && (mask & 2)) same = last->code == ss->code_addr && last->const_offset == ss->const_offset && last->const_size == ss->const_size;
        for (uint32_t m = mask >> 3; same && m; m &= m - 1) {
            unsigned i = (unsigned)__builtin_ctz(m);
            same = last->ubuf[i].addr == st.ubuf[1][i].addr && last->ubuf[i].size == st.ubuf[1][i].size;
        }
    }
    if (same) {
        atomic_fetch_add_explicit(&stage_reuse_hits, 1, memory_order_relaxed);
        if (dyn && ndyn) { memcpy(dyn + *ndyn, last->offsets, sizeof last->offsets[0] * last->n); *ndyn += last->n; }
        return last->descriptor;
    }
    uint32_t offsets[32];
    int n = 0;
    VkDescriptorSet descriptor = stage_set(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, offsets, &n);
    last->p = p; last->si = si; last->program = st.program; last->layout = layout;
    last->seq = vk_pending_seq(); last->sets = setc_gen;
    last->guest = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED); last->serial = uub_serial; last->gpu = gw_gen; last->opts = opts;
    last->mask = mask; last->ntex = si->ntex;
    last->code = ss->code_addr; last->const_offset = ss->const_offset; last->const_size = ss->const_size;
    memcpy(last->ubuf, st.ubuf[1], sizeof last->ubuf); memcpy(last->sbuf, st.sbuf[1], sizeof last->sbuf);
    memcpy(last->row, rscale_row0, sizeof last->row); memcpy(last->tint, tint, sizeof last->tint);
    memcpy(last->images, pre_ii, sizeof *pre_ii * si->ntex);
    memcpy(last->scales, drw.tex_sc[1], sizeof last->scales[0] * si->ntex);
    last->descriptor = descriptor; last->n = n; memcpy(last->offsets, offsets, sizeof offsets[0] * n);
    if (dyn && ndyn) { memcpy(dyn + *ndyn, offsets, sizeof offsets[0] * n); *ndyn += n; }
    return descriptor;
}
// Off (the default), the draw goes straight to stage_set: the cache's checks and counters cost ~2% of the render thread at
// 720p when they ran for every draw.
static inline VkDescriptorSet stage_set_reuse(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si,
                                              const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                              const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, int *ndyn) {
    if (!stage_reuse_mode()) return stage_set(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
    return stage_set_reuse_on(p, layout, set, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
}
// STAGE_REUSE_TEST_END

// ================================================================== compute
typedef struct { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3]; } CsProg;

// Compute pipelines by translated shader and group size, whoever made them first (a dispatch or the pre-warm), as
// WarmPipe for graphics.
typedef struct CsBuild {
    const ShaderInfo *si;
    uint32_t local[3];
    int nbinds;
    VkBindingInfo binds[MAX_BIND];
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkPipeline pipe;
    _Atomic int state;  // 1 being built, 2 ready, 3 failed
    struct CsBuild *next;
} CsBuild;
static CsBuild *cs_builds;

static bool cs_get(const ShaderInfo *si, const uint32_t local[3], CsBuild **out) {
    pthread_mutex_lock(&warm_lock);
    CsBuild *c = cs_builds;
    while (c && !(c->si == si && !memcmp(c->local, local, sizeof c->local))) c = c->next;
    if (!c) {
        c = calloc(1, sizeof *c);
        c->si = si;
        memcpy(c->local, local, sizeof c->local);
        c->state = 1;
        c->next = cs_builds;
        cs_builds = c;
        pthread_mutex_unlock(&warm_lock);
        *out = c;
        return true;
    }
    while (atomic_load(&c->state) == 1) pthread_cond_wait(&warm_cond, &warm_lock);
    pthread_mutex_unlock(&warm_lock);
    *out = c;
    return false;
}

static void cs_make(CsBuild *c) {
    VkResult r = VK_ERROR_UNKNOWN;
    size_t n = 0;
    uint32_t *spv = vk_glsl_to_spirv(c->si->msl, STAGE_COMPUTE, "cs", &n);
    if (spv) {
        c->nbinds = vk_reflect(spv, n, c->binds, MAX_BIND);
        VkShaderModule m = vk_module(spv, n);
        free(spv);
        VkDescriptorSetLayout sl[2] = {0};
        c->layout = make_layout(c->binds, c->nbinds, sl, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0, false, false);
        c->set_layout = sl[0];
        VkSpecializationMapEntry me[4] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {GATHER_BIAS_ID, 12, 4}};
        struct { uint32_t local[3]; float bias; } sd = {{c->local[0], c->local[1], c->local[2]}, vk_gather_bias()};
        VkSpecializationInfo spec = {4, me, sizeof sd, &sd};
        VkPipelineCreationFeedback fb = {0};
        VkPipelineCreationFeedbackCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
                                                    .pPipelineCreationFeedback = &fb};
        VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .pNext = &fci,
                                          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                    .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                    .pSpecializationInfo = &spec},
                                          .layout = c->layout};
        uint64_t mlk = mvk_modules_lock(m, VK_NULL_HANDLE);
        pipe_at.step = "a compute program";
        r = m ? vk_create_compute_pipelines(g_vk.pcache, 1, &ci, &c->pipe) : VK_ERROR_INVALID_SHADER_NV;
        pipe_at.step = NULL;
        mvk_modules_unlock(mlk);
        if (r == VK_SUCCESS) cache_feedback(&fb);
        else LOG("[compute] pipeline failed: %d\n", r);
    }
    pthread_mutex_lock(&warm_lock);
    atomic_store(&c->state, r == VK_SUCCESS ? 2 : 3);
    pthread_cond_broadcast(&warm_cond);
    pthread_mutex_unlock(&warm_lock);
}

// One already built or failed (NULL: missing, or still being built), as warm_ready for graphics. Entries are never freed.
static CsBuild *cs_ready(const ShaderInfo *si, const uint32_t local[3]) {
    pthread_mutex_lock(&warm_lock);
    CsBuild *c = cs_builds;
    while (c && !(c->si == si && !memcmp(c->local, local, sizeof c->local))) c = c->next;
    CsBuild *ready = c && atomic_load(&c->state) >= 2 ? c : NULL;
    pthread_mutex_unlock(&warm_lock);
    return ready;
}

static void cs_fill(CsProg *cp, CsBuild *c) {
    cp->p.nbinds = c->nbinds;
    memcpy(cp->p.binds, c->binds, sizeof c->binds[0] * (size_t)c->nbinds);
    prog_index_sets(&cp->p);
    stage_reuse_plan(&cp->p);
    cp->p.set_layout[0] = c->set_layout;
    cp->p.layout = c->layout;
    cp->pipe = c->pipe;
    atomic_store(&cp->p.state, atomic_load(&c->state) == 2 ? 1 : 2);
}

static void build_compute(void *arg) {
    CsProg *cp = arg;
    uint64_t pt0 = SDL_GetTicksNS();
    SW_ZONE("compile compute");
    CsBuild *c;
    if (cs_get(cp->si, cp->local, &c)) {
        cs_make(c);
        if (atomic_load(&c->state) == 2) pso_record(2, vk_translate_id(cp->si), 0, cp->local, sizeof cp->local);
        atomic_fetch_add(&stat_compiles, 1);
        atomic_fetch_add(&prof_c_comp, SDL_GetTicksNS() - pt0);
        perfcount_add(PC_BUILDS, 1); perfcount_add(PC_BUILD_NS, SDL_GetTicksNS() - pt0);
    } else {
        atomic_fetch_add(&stat_warm, 1);
    }
    cs_fill(cp, c);
}

// Compute programs by code address, in a table that grows. It had 256 places: the game's shaders come back at other
// addresses as it loads them, and after about two hours of play (#639) the table was full. From then on a program not in
// it was made again at every dispatch, and the dispatch waited for it: 120 fps down to 70.
#define CS_TAB 1024
static struct CsEnt *cs_slot(uint64_t addr) {
    uint32_t i = (uint32_t)((addr * 0x9E3779B97F4A7C15ull) >> 32) & (g_cs_cap - 1);
    while (g_cs_tab[i].addr && g_cs_tab[i].addr != addr) i = (i + 1) & (g_cs_cap - 1);
    return &g_cs_tab[i];
}
static void cs_grow(void) {
    struct CsEnt *old = g_cs_tab;
    uint32_t n = g_cs_cap;
    g_cs_cap = n ? n * 2 : CS_TAB;
    g_cs_tab = calloc(g_cs_cap, sizeof *g_cs_tab);
    for (uint32_t i = 0; i < n; i++) if (old[i].addr) *cs_slot(old[i].addr) = old[i];
    free(old);
    if (n) LOG("[vk] compute program table: %u programs, %u -> %u slots\n", g_cs_n, n, g_cs_cap);
}

static CsProg *compute_program(NvnProgram *np) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    if (!g_cs_cap) cs_grow();
    struct CsEnt *e = cs_slot(ss->code_addr);
    if (e->addr) return e->cp;
    if ((g_cs_n + 1) * 2 > g_cs_cap) { cs_grow(); e = cs_slot(ss->code_addr); }
    CsProg *cp = calloc(1, sizeof *cp);
    e->addr = ss->code_addr;
    e->cp = cp;
    g_cs_n++;
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    ShaderKey k = {0};
    k.glsl = 1;
    k.shared_size = ss->control ? *(const uint32_t *)(ss->control + 0x754) : 0;  // (next to the group size at 0x748)
    pthread_mutex_lock(&translate_lock);
    cp->si = vk_translate_cached((const uint8_t *)(uintptr_t)ss->code_addr, ss->const_offset ? ss->const_offset : 0x10000, STAGE_COMPUTE, &k);
    pthread_mutex_unlock(&translate_lock);
    cp->p.vi = cp->si;
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)ss->code_addr);
        dump_failed_shader(ss->code_addr, ss->const_offset ? ss->const_offset : 0x10000, "cs");
        if (ss->control) dump_failed_shader((uint64_t)(uintptr_t)ss->control, 0x800, "cs_control");
        atomic_store(&cp->p.state, 2);
        return cp;
    }
    for (int i = 0; i < 3; i++) {
        cp->local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!cp->local[i]) cp->local[i] = 1;
    }
    save_glsl(cp->si->msl, ss->code_addr, "cs");
    cp->si = load_glsl(cp->si, ss->code_addr, "cs"); cp->p.vi = cp->si;
    CsBuild *ready = sync_shaders() ? NULL : cs_ready(cp->si, cp->local);
    if (ready) {
        cs_fill(cp, ready);
        atomic_fetch_add(&stat_warm, 1);
    } else {
        run_job(build_compute, cp);
    }
    return cp;
}

// ================================================================== pipeline list and pre-warm
// Every pipeline a draw or a dispatch builds is recorded in cache/vk_pipelines.list: its translated stages (by
// translation id, vk_translate_id) and the fixed state it bakes in (PipeState; compute: the group size). At the next
// start, worker threads build the listed pipelines while the game boots - translations from cache/xlate, SPIR-V from
// cache/spirv, the driver's code from the pipeline cache (device.c) - into the tables draws look in (ProgBuild,
// WarmPipe, CsBuild). The first frame that looks like gameplay (PSO_WAIT_DRAWS draws or more) waits for the rest;
// device.c shows a bar when that takes more than a moment. A draw needing a pipeline a worker is building waits for
// that one; one not reached yet the draw builds itself, as without the list. Pipelines missing from the list build
// where first needed, synchronously as before, and join it.
// One record per pipeline: damaged and repeated records are dropped when the list is read (and the file rewritten).
// New records go to the end of the file every second (vk_pso_flush, from device.c's saver thread) and at exit. The
// header names the GPU and the shader translator build the list is for (each record's check covers them too):
// another, and it starts over. Not the driver: a new driver empties the pipeline cache, and the list is what rebuilds
// it before the game needs it. SAVAGEWIND_NO_SHADER_WARM=1: no pre-warm (pipelines are still recorded).
// A fresh install has no list: setup's precompilation makes every shader's libraries, but the final pipelines (a
// program with the fixed state of a draw) are only known from play, so a first boot still linked every one where
// first drawn (270-706 in the first 45 s on the Steam Deck). The pipeline seed (precompile.c, vk_pipelines.seed: the
// list of a developer's playthrough in a portable form, by shader binary hash and key) fills the list at the
// precompilation, so the first boot pre-warms like a second one. vk_pso_add / vk_pso_records are its way in and out.
#define PSO_LIST_VERSION 1
#define PSO_WAIT_DRAWS 800
typedef struct { char magic[8]; uint32_t version, rec_size, vendor, device; char shaders[64]; } PsoHeader;
typedef struct {
    uint32_t kind;   // 1 graphics, 2 compute
    uint32_t check;  // low half of pso_hash
    uint64_t id[2];  // translation ids: vertex and fragment, or compute and 0
    union { PipeState g; uint32_t local[3]; } u;
} PsoRec;

static pthread_mutex_t pso_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t pso_seed;    // GPU, translator build, list version
static uint64_t *pso_known;  // pso_hash of the records in the file and pending (open addressing, 0 = free)
static size_t pso_known_cap, pso_known_n;
static PsoRec *pso_pend;     // records not written yet
static int pso_npend, pso_pend_cap;
static PsoRec *pso_recs;     // the list as read at start: what the pre-warm builds
static int pso_nrecs;
static _Atomic int pso_next, pso_finished, pso_workers, pso_built, pso_found, pso_skipped, pso_left;
static _Atomic bool pso_running, pso_stopped;  // (stopped: the program is ending, vk_pso_prewarm_stop)
static uint64_t pso_t0, pso_mem0, pso_reads0, pso_reads0_ns;  // (as it starts: free memory, and cache_pack_reads)

static void pso_header(PsoHeader *h) {
    memset(h, 0, sizeof *h);
    memcpy(h->magic, "SWPSOLST", 8);
    h->version = PSO_LIST_VERSION;
    h->rec_size = sizeof(PsoRec);
    h->vendor = g_vk.props.vendorID;
    h->device = g_vk.props.deviceID;
    snprintf(h->shaders, sizeof h->shaders, "%s", vk_shader_version());
}

static uint64_t pso_hash(const PsoRec *r) {
    uint64_t h = hash_words(pso_seed ^ r->kind, r->id, sizeof r->id);
    h = hash_words(h, &r->u, sizeof r->u);
    return h ? h : 1;
}

static bool pso_known_add(uint64_t h) {  // (pso_lock held) false: there already
    if ((pso_known_n + 1) * 2 > pso_known_cap) {
        size_t cap = pso_known_cap ? pso_known_cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < pso_known_cap; i++) {
            if (!pso_known[i]) continue;
            size_t j = pso_known[i] & (cap - 1);
            while (t[j]) j = (j + 1) & (cap - 1);
            t[j] = pso_known[i];
        }
        free(pso_known);
        pso_known = t;
        pso_known_cap = cap;
    }
    size_t j = h & (pso_known_cap - 1);
    for (; pso_known[j]; j = (j + 1) & (pso_known_cap - 1))
        if (pso_known[j] == h) return false;
    pso_known[j] = h;
    pso_known_n++;
    return true;
}

static bool pso_record(int kind, uint64_t id0, uint64_t id1, const void *state, size_t n) {
    if (!id0 || (kind == 1 && !id1)) return false;  // (translations not cached: debugging switches)
    PsoRec r;
    memset(&r, 0, sizeof r);
    r.kind = (uint32_t)kind;
    r.id[0] = id0;
    r.id[1] = id1;
    memcpy(&r.u, state, n < sizeof r.u ? n : sizeof r.u);
    uint64_t h = pso_hash(&r);
    r.check = (uint32_t)h;
    pthread_mutex_lock(&pso_lock);
    bool added = pso_known_add(h);
    if (added) {
        if (pso_npend == pso_pend_cap) {
            pso_pend_cap = pso_pend_cap ? pso_pend_cap * 2 : 256;
            pso_pend = realloc(pso_pend, (size_t)pso_pend_cap * sizeof *pso_pend);
        }
        pso_pend[pso_npend++] = r;
    }
    pthread_mutex_unlock(&pso_lock);
    return added;
}

void vk_pso_flush(void) {
    pthread_mutex_lock(&pso_lock);
    if (pso_npend && pso_seed) {
        char path[512];
        vk_cache_path(path, sizeof path, "vk_pipelines.list");
        FILE *f = fopen(path, "ab");
        if (f) {
            fseek(f, 0, SEEK_END);
            bool ok = true;
            if (ftell(f) == 0) {
                PsoHeader h;
                pso_header(&h);
                ok = fwrite(&h, sizeof h, 1, f) == 1;
            }
            ok = ok && fwrite(pso_pend, sizeof *pso_pend, (size_t)pso_npend, f) == (size_t)pso_npend;
            if (fclose(f)) ok = false;
            if (ok) pso_npend = 0;  // (else tried again next time; a part written is dropped by its check when read)
        }
    }
    pthread_mutex_unlock(&pso_lock);
}

static bool pso_loaded;
static void pso_load(void) {
    if (pso_loaded) return;
    pso_loaded = true;
    PsoHeader want;
    pso_header(&want);
    pso_seed = hash_words(0xcbf29ce484222325ull, &want, sizeof want);
    char path[512];
    vk_cache_path(path, sizeof path, "vk_pipelines.list");
    FILE *f = fopen(path, "rb");
    const char *why = f ? NULL : "no file yet";
    int bad = 0, dup = 0;
    bool rewrite = false;
    if (f) {
        PsoHeader h;
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (size < (long)sizeof h || fread(&h, sizeof h, 1, f) != 1) why = "too short";
        else if (getenv("SAVAGEWIND_PSO_ANY_VERSION")) {  // (the seed's export of another build's list: as the file names it)
            memcpy(want.shaders, h.shaders, sizeof want.shaders);
            pso_seed = hash_words(0xcbf29ce484222325ull, &want, sizeof want);
        }
        if (!why && (memcmp(h.magic, want.magic, 8) || h.version != want.version || h.rec_size != want.rec_size)) why = "older format";
        else if (!why && getenv("SAVAGEWIND_PSO_FOREIGN")) {  // (--seed-from-report: a player's list, any GPU and build)
            memcpy(want.shaders, h.shaders, sizeof want.shaders);
            want.vendor = h.vendor, want.device = h.device;
            pso_seed = hash_words(0xcbf29ce484222325ull, &want, sizeof want);
        }
        if (!why && (h.vendor != want.vendor || h.device != want.device)) why = "made on another GPU";
        else if (!why && memcmp(h.shaders, want.shaders, sizeof h.shaders)) why = "made by another shader translator build";
        if (why) {
            rewrite = true;
        } else {
            long n = (size - (long)sizeof h) / (long)sizeof(PsoRec);
            if ((size - (long)sizeof h) % (long)sizeof(PsoRec)) bad++;  // (cut short)
            pso_recs = malloc((size_t)(n ? n : 1) * sizeof *pso_recs);
            n = pso_recs ? (long)fread(pso_recs, sizeof *pso_recs, (size_t)n, f) : 0;
            pthread_mutex_lock(&pso_lock);
            for (long i = 0; i < n; i++) {
                PsoRec *r = &pso_recs[i];
                uint64_t rh = pso_hash(r);
                if ((r->kind != 1 && r->kind != 2) || r->check != (uint32_t)rh) bad++;
                else if (!pso_known_add(rh)) dup++;
                else pso_recs[pso_nrecs++] = *r;
            }
            pthread_mutex_unlock(&pso_lock);
            rewrite = bad || dup;
        }
        fclose(f);
    }
    if (rewrite) {  // (the good records only, or just the header)
        char tmp[540];
        snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
        FILE *o = fopen(tmp, "wb");
        bool ok = o && fwrite(&want, sizeof want, 1, o) == 1 &&
                  fwrite(pso_recs, sizeof *pso_recs, (size_t)pso_nrecs, o) == (size_t)pso_nrecs;
        if (o && fclose(o)) ok = false;
        if (!ok || !vk_replace_file(tmp, path)) remove(tmp);
    }
    if (why) LOG("[pso] pipeline list: starts empty (%s: %s)\n", path, why);
    else LOG("[pso] pipeline list: %d pipelines (%d damaged and %d repeated records dropped)\n", pso_nrecs, bad, dup);
}

// (precompile.c, the pipeline seed) the list's records, each as kind (1 graphics, 2 compute), its translation ids and
// the fixed state's bytes (a PipeState, or the group size); and a record added (pending, written by vk_pso_flush;
// one the list has is dropped). Both after the device is up (the list's header names it).
size_t vk_pso_state_size(void) { return sizeof(PipeState); }

int vk_pso_records(int (*fn)(void *ctx, int kind, const uint64_t id[2], const void *state, size_t n), void *ctx) {
    pso_load();
    int sent = 0;
    for (int i = 0; i < pso_nrecs; i++) {
        const PsoRec *r = &pso_recs[i];
        if (fn(ctx, (int)r->kind, r->id, &r->u, r->kind == 1 ? sizeof r->u.g : sizeof r->u.local)) sent++;
    }
    return sent;
}

// The seed's records carry the fixed state of the device that made it, and this one draws some of the same pipelines
// with another: the record as it is never matches a draw here, and its pipeline was built where first drawn after all.
// On an M4 (MoltenVK) 6499 of the seed's 12936 graphics records were such, and a 90 s walk from a fresh install built
// 115-268 pipelines in play (5-50 ms each without pipeline libraries, their draws skipped until then: materials
// appearing late), 94% of them a seeded record with only this changed:
//   - Mali, MoltenVK and Turnip attach a texture bound to two colour slots once (begin_pass: BOTW's G-buffer passes bind
//     targets 1 and 3 again as 2 and 4, so slots 2 and 4 have no format in their passes; another of its passes binds
//     targets 3 and 2 again as 4 and 5);
//   - without attachment feedback loops a pipeline is never made with one (the draw samples a copy instead).
// The record has formats, not views: a slot repeating another's format is taken as a duplicate only in these layouts.
// s becomes what this device draws it as; false: the same.
static bool pso_host_variant(PipeState *s) {
    bool changed = false;
    static int dedup = -1;  // (as begin_pass)
    if (dedup < 0) dedup = (getenv("SAVAGEWIND_VK_DEDUP_ATTACHMENTS") && atoi(getenv("SAVAGEWIND_VK_DEDUP_ATTACHMENTS")) != 0) | g_vk.turnip;
    if (g_vk.is_mali || g_vk.moltenvk || dedup) {
        static const int8_t dups[][4] = {{2, 1, 4, 3}, {4, 3, 5, 2}};  // (slot, the slot it repeats) twice
        for (size_t d = 0; d < sizeof dups / sizeof *dups; d++) {
            int a = dups[d][0], ao = dups[d][1], b = dups[d][2], bo = dups[d][3];
            if (s->color[ao] && s->color[a] == s->color[ao] && s->color[bo] && s->color[b] == s->color[bo]) {
                s->color[a] = s->color[b] = VK_FORMAT_UNDEFINED;
                changed = true;
                break;
            }
        }
    }
    if (s->feedback && !g_vk.feedback_loop) {
        s->feedback = 0;
        changed = true;
    }
    return changed;
}

bool vk_pso_add(int kind, uint64_t id0, uint64_t id1, const void *state, size_t n) {
    pso_load();
    if ((kind != 1 && kind != 2) || n > sizeof(((PsoRec *)0)->u)) return false;
    bool added = pso_record(kind, id0, id1, state, n);
    if (kind == 1 && n == sizeof(PipeState)) {  // (and as this device draws it: both, the record's own may be drawn too)
        PipeState s;
        memcpy(&s, state, sizeof s);
        if (pso_host_variant(&s) && pso_record(kind, id0, id1, &s, sizeof s)) added = true;
    }
    return added;
}

// The output kind (ShaderKey rt_kind, as rt_kind() gives it for a format) of a colour target drawn in Vulkan format f
static int rt_kind_of_vk(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_SINT: return g_vk.is_mali ? 8 : 1;
    case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_SINT: return g_vk.is_mali ? 7 : 1;
    case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32A32_SINT: return 1;
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: return g_vk.is_mali ? 6 : 2;
    case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT: return g_vk.is_mali ? 5 : 2;
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32B32A32_UINT: return 2;
    default: return 0;
    }
}

// (precompile.c, the pipeline seed) The fragment shader's key as this device translates a seeded draw's. Mali and
// MoltenVK write a colour target in its view's format (rt_format): a float texture drawn through an integer view
// (BOTW's NPC speech bubbles, a BC4 texture through an RGBA16 UINT view) has an integer output here, where the GPU
// that made the seed kept the float one, so the seed's translation is never the one drawn. The record's target
// formats are the views' (the attachments), so the kind follows from them. false: the key is the same.
bool vk_pso_fragment_key(const void *state, size_t n, ShaderKey *fk) {
    if ((!g_vk.is_mali && !g_vk.moltenvk) || n != sizeof(PipeState)) return false;
    const PipeState *s = state;
    bool changed = false;
    for (uint32_t i = 0; i < s->ncolor && i < 8; i++) {
        int k = s->color[i] ? rt_kind_of_vk(s->color[i]) : 0;
        if (k && fk->rt_kind[i] != k) fk->rt_kind[i] = (uint8_t)k, changed = true;
    }
    return changed;
}

// The fixed state of a record is something this device can build (the list is not keyed by driver).
static bool pso_state_ok(const PipeState *s) {
    if (s->ncolor > 8 || s->topo_class > 2 || !s->samples || s->samples > 64 || (s->samples & (s->samples - 1))) return false;
    if (s->feedback && !g_vk.feedback_loop) return false;
    for (int i = 0; i < 17; i++)
        if (s->divisor[i] > 1 && !g_vk.divisor) return false;
    for (int i = 0; i < 32; i++)
        if (((s->attr_mask >> i) & 1) && (s->attr_bind[i] > ZERO_BINDING || s->attr_fmt[i] >= 256 ||
                                          vertex_format_supported(s->attr_fmt[i]) != s->attr_fmt[i]))
            return false;
    return true;
}

static void pso_warm_one(const PsoRec *r) {
    if (npipe_left && pipe_left_has(pipe_left, npipe_left, r->id[0], r->id[1])) { atomic_fetch_add(&pso_left, 1); return; }
    pipe_at.id[0] = r->id[0], pipe_at.id[1] = r->id[1], pipe_at.warm = true;
    if (r->kind == 1) {
        ShaderInfo *vi = vk_translate_load_id(r->id[0], STAGE_VERTEX);
        ShaderInfo *fi = vi ? vk_translate_load_id(r->id[1], STAGE_FRAGMENT) : NULL;
        bool made;
        const ProgBuild *b = fi && pso_state_ok(&r->u.g) ? prog_build(vi, fi, &made) : NULL;
        if (!b) { atomic_fetch_add(&pso_skipped, 1); return; }
        WarmPipe *w;
        if (!warm_get(vi, fi, &r->u.g, &w)) { atomic_fetch_add(&pso_found, 1); return; }
        VkPipeline p;
        bool linked;
        VkResult res = make_graphics(&r->u.g, b->v, b->f, b->vs, b->fs, b->layout, &p, &linked);
        if (res == VK_SUCCESS && linked) whole_for(w, b->vs, b->fs, b->layout);
        if (res == VK_SUCCESS && !linked && g_vk.shader_stats) shader_stats_extra(&r->u.g, b->vs, b->fs, b->layout, w);
        warm_done(w, p, res);
    } else {
        ShaderInfo *si = vk_translate_load_id(r->id[0], STAGE_COMPUTE);
        if (!si) { atomic_fetch_add(&pso_skipped, 1); return; }
        CsBuild *c;
        if (!cs_get(si, r->u.local, &c)) { atomic_fetch_add(&pso_found, 1); return; }
        cs_make(c);
    }
    atomic_fetch_add(&pso_built, 1);
}

uint64_t vk_pso_spirv_key(const ShaderInfo *si, int stage) {
    char *fixed = stage == STAGE_COMPUTE ? NULL : fixed_source(si, stage);
    uint64_t h = vk_spirv_key(fixed ? fixed : si->msl, stage);
    free(fixed);
    return h;
}

typedef struct { uint64_t id; int stage; } PsoShader;
static int pso_shader_cmp(const void *a, const void *b) {
    const PsoShader *x = a, *y = b;
    return x->id != y->id ? (x->id > y->id) - (x->id < y->id) : x->stage - y->stage;
}

// (one worker before the first pipeline, the others wait) On a hard drive, the shaders of the list read into memory in
// file order. The pre-warm asks for its ~10000 entries of the two packs one at a time and all over them: with the files
// out of the system's cache, as at the first start after the PC starts, that is a seek each (#1580). Reading the packs
// whole first was no help on a PC short of memory: they were gone again before they were used (#1961). At most half of
// the free memory; with less than that takes, or not known, the pack is read whole all the same.
static void pso_read_shaders(void) {
    if (!vk_shader_cache_slow()) return;
    const char *e = getenv("SAVAGEWIND_CACHE_READ_AHEAD");
    uint64_t t0 = plat_now_ns(), room = plat_memory_free(), need = 0, got[2] = {0};
    size_t n = 0, k = 0;
    PsoShader *s = e && atoi(e) == 2 ? NULL : malloc(((size_t)pso_nrecs * 2 + 1) * sizeof *s);
    uint64_t *ids = s ? malloc(((size_t)pso_nrecs * 2 + 1) * sizeof *ids) : NULL;
    if (!ids) { free(s); vk_shader_cache_read_ahead(true, true); return; }
    for (int i = 0; i < pso_nrecs; i++) {
        const PsoRec *r = &pso_recs[i];
        s[n++] = (PsoShader){r->id[0], r->kind == 1 ? STAGE_VERTEX : STAGE_COMPUTE};
        if (r->kind == 1) s[n++] = (PsoShader){r->id[1], STAGE_FRAGMENT};
    }
    qsort(s, n, sizeof *s, pso_shader_cmp);
    for (size_t i = 0; i < n; i++)
        if (!k || pso_shader_cmp(&s[k - 1], &s[i])) s[k++] = s[i];
    for (size_t i = 0; i < k; i++) ids[i] = s[i].id;
    got[0] = cache_pack_hold(vk_translation_pack(), ids, k, room / 2, &need);
    if (need && !got[0]) vk_shader_cache_read_ahead(true, false);
    uint64_t t1 = plat_now_ns();
    // (what SPIR-V they need is known from their sources only, as stage_build and cs_make give them)
    n = 0;
    for (size_t i = 0; i < k; i++) {
        ShaderInfo *si = vk_translate_load_id(s[i].id, s[i].stage);
        if (!si || !si->msl) continue;
        ids[n++] = vk_pso_spirv_key(si, s[i].stage);
    }
    uint64_t t2 = plat_now_ns();
    got[1] = cache_pack_hold(vk_spirv_pack(), ids, n, plat_memory_free() / 2, &need);
    if (need && !got[1]) vk_shader_cache_read_ahead(false, true);
    LOG("[pso] the list's %zu shaders read in file order: %.1f MB of translations in %.0f ms, %.1f MB of SPIR-V in %.0f ms "
        "(%.0f ms to tell which); %llu MB of memory free before\n", k, got[0] / 1048576.0, (t1 - t0) / 1e6, got[1] / 1048576.0,
        (plat_now_ns() - t2) / 1e6, (t2 - t1) / 1e6, (unsigned long long)(room >> 20));
    free(ids);
    free(s);
}

static void pso_shaders_used(void) {  // (those read for pipelines this device can't build, or a draw built first)
    vk_shader_cache_let_go();
}

// What earlier crashes and setup left out, for this GPU, driver and translator. false: the driver stopped the last
// pre-warms one after another, and this one is not made (its pipelines are built where first drawn).
static bool pipe_left_load(void) {
    PsoHeader h;
    pso_header(&h);
    const uint32_t driver = g_vk.props.driverVersion;
    const uint64_t key = hash_words(hash_words(0xcbf29ce484222325ull, &h, sizeof h), &driver, sizeof driver);
    vk_cache_path(pipe_left_path, sizeof pipe_left_path, "vk_prewarm_left.bin");
    pipe_left_key = key;
    free(pipe_left), pipe_left = NULL, npipe_left = 0;
    FILE *f = fopen(pipe_left_path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f) / (long)sizeof *pipe_left;
        fseek(f, 0, SEEK_SET);
        if (n > 0 && (pipe_left = malloc(sizeof *pipe_left * (size_t)n)))
            npipe_left = pipe_left_keep(pipe_left, (int)fread(pipe_left, sizeof *pipe_left, (size_t)n, f), key);
        fclose(f);
    }
    rt_pipe_crash_note = pipe_at_note;
    // (a process of setup's own, on AMD's compiler: the one that started it counts, and goes on with each crash)
    if (pipe_left_in_a_row(pipe_left, npipe_left) < PIPE_LEFT_CRASHES_MAX || shader_apart_process()) return true;
    LOG("[pso] no pre-warm: the driver crashed in the last %d, one after another (cache/vk_prewarm_left.bin). Pipelines are "
        "built where first drawn\n", pipe_left_in_a_row(pipe_left, npipe_left));
    return false;
}

static void pipe_left_ended(void) {  // (the pre-warm got to its end)
    int n = atomic_load(&pso_left);
    if (n) LOG("[pso] %d pipelines left to the game: the driver crashed in them or in one of their shaders before "
               "(cache/vk_prewarm_left.bin)\n", n);
    PipeLeft l = {pipe_left_key, {0, 0}, PIPE_LEFT_DONE, 0};
    if (pipe_left_in_a_row(pipe_left, npipe_left)) pipe_left_write(&l);
}

// precompile.c: a shader setup leaves out, as the translation it is drawn with
void vk_pso_leave_out(uint64_t id, int stage) {
    if (!pipe_left_path[0]) pipe_left_load();
    PipeLeft l = {pipe_left_key, {stage == STAGE_FRAGMENT ? 0 : id, stage == STAGE_FRAGMENT ? id : 0}, PIPE_LEFT_SETUP, 0};
    for (int i = 0; i < npipe_left; i++)
        if (!memcmp(&pipe_left[i], &l, sizeof l)) return;
    pipe_left_write(&l);  // (read by the pre-warm that comes after setup, and by those of the next starts)
}

static void pso_worker_done(void) {
    if (atomic_fetch_sub(&pso_workers, 1) == 1) {
        pso_shaders_used();
        if (atomic_load(&pso_stopped) && atomic_load(&pso_finished) < pso_nrecs) {
            // (cut short: it says nothing about the driver's crashes before it, nor about how good the caches are)
            LOG("[pso] pre-warm stopped by the exit: %d of %d pipelines done\n", atomic_load(&pso_finished), pso_nrecs);
            atomic_store(&pso_running, false);
            return;
        }
        LOG("[pso] pre-warm done in %.0f ms: %d pipelines built, %d built first by draws, %d skipped (shaders missing or "
            "state unsupported); pipeline cache %d hits, %d misses; shader libraries %d from the precompiled shaders, %d not "
            "in them\n", (SDL_GetTicksNS() - pso_t0) / 1e6, atomic_load(&pso_built), atomic_load(&pso_found), atomic_load(&pso_skipped),
            atomic_load(&pso_cache_hits), atomic_load(&pso_cache_misses), atomic_load(&pre_libs_found), atomic_load(&pre_libs_missed));
        // The same in plain words, with what the two files were at this start: a player's log says whether the caches
        // work there (#1961: minutes at every start). The driver's time for a shader that neither file had tells the rest:
        // a few ms, it had it in a cache of its own; tens of ms, it compiled it. Other pipelines are links of these.
        int miss = atomic_load(&pso_cache_misses), untold = atomic_load(&pso_cache_untold);
        double miss_ms = atomic_load(&pso_miss_ns) / 1e6;
        char rest[80] = "";
        if (untold) snprintf(rest, sizeof rest, ", %d the driver tells nothing about", untold);
        int elsewhere = atomic_load(&pre_libs_elsewhere);
        LOG("[pso] shaders for it: %d from vk_precompiled.bin (%s), %d not from it but from the driver's own cache, %d from "
            "vk_pipelines.bin (%s), both files with what this start made before; %d in none (the driver took %.1f ms for "
            "each)%s\n", atomic_load(&pre_libs_found) - elsewhere, vk_cache_file_state(true), elsewhere,
            atomic_load(&pso_cache_hits), vk_cache_file_state(false), miss, miss ? miss_ms / miss : 0.0, rest);
        pipe_left_ended();
        vk_precompiled_answered(atomic_load(&pre_libs_found) - elsewhere, atomic_load(&pre_libs_found) + atomic_load(&pre_libs_missed));
        // Whether it was the disk: ~10 ms an entry is a hard drive's seek, and little free memory why they weren't in it
        uint64_t reads, ns;
        cache_pack_reads(&reads, &ns);
        reads -= pso_reads0, ns -= pso_reads0_ns;
        LOG("[pso] meanwhile %llu entries of the shader caches were read one at a time, %.2f ms each; %llu MB of memory "
            "free as it started, %llu MB now\n", (unsigned long long)reads, reads ? ns / 1e6 / reads : 0.0,
            (unsigned long long)(pso_mem0 >> 20), (unsigned long long)(plat_memory_free() >> 20));
        atomic_store(&pso_running, false);
    }
}

static void *pso_worker(void *arg) {
    (void)arg;
    prof_thread_name("pso-worker");
    extern void vk_pipeline_cache_wait(void);
    vk_pipeline_cache_wait();  // (MoltenVK: the pipeline cache loading on a thread of its own, device.c)
    static pthread_once_t ahead = PTHREAD_ONCE_INIT;
    pthread_once(&ahead, pso_read_shaders);
    // (debugging) SAVAGEWIND_PSO_SLOW_MS=<n>: each pipeline takes n ms longer, to see the wait and its bar (device.c
    // then saves the first bar frame as build/pso_wait.png)
    int slow = getenv("SAVAGEWIND_PSO_SLOW_MS") ? atoi(getenv("SAVAGEWIND_PSO_SLOW_MS")) : 0;
    for (int i; !atomic_load(&pso_stopped) && (i = atomic_fetch_add(&pso_next, 1)) < pso_nrecs;) {
        pso_warm_one(&pso_recs[i]);
        if (slow > 0) SDL_Delay((Uint32)slow);
        atomic_fetch_add(&pso_finished, 1);
    }
    pso_worker_done();
    return NULL;
}

// ---- shader precompilation (precompile.c): one pipeline per program, built and thrown away, so that the driver
// compiles its shaders and keeps them in its own shader cache. A pipeline with the same shaders and other fixed state
// costs a few ms afterwards instead of the full compile (~30 ms a program measured; another vertex layout costs
// nothing, other blending / target formats / write masks 4-5 ms). The color targets, depth, blending and write masks
// are what the pipeline list met most for fragment shaders writing the same targets, else RGBA8 without blending.
// Not into the pipeline cache (it would hold every program of the game, ~55 KB each).
typedef struct { uint32_t omap; PipeState s; int count; } WarmOut;
static WarmOut *warm_outs;
static int nwarm_outs;
static pthread_once_t warm_outs_once = PTHREAD_ONCE_INIT;

static void warm_outs_init(void) {  // (from the pipeline list read at start)
    for (int i = 0; i < pso_nrecs; i++) {
        const PsoRec *r = &pso_recs[i];
        if (r->kind != 1) continue;
        ShaderInfo *fi = vk_translate_load_id(r->id[1], STAGE_FRAGMENT);
        if (!fi || !fi->msl) continue;
        PipeState o;  // (the output part)
        memset(&o, 0, sizeof o);
        o.ncolor = r->u.g.ncolor;
        memcpy(o.color, r->u.g.color, sizeof o.color);
        o.depth = r->u.g.depth;
        o.stencil = r->u.g.stencil;
        o.samples = r->u.g.samples;
        o.blend_on = r->u.g.blend_on;
        memcpy(o.blend, r->u.g.blend, sizeof o.blend);
        memcpy(o.write_mask, r->u.g.write_mask, sizeof o.write_mask);
        o.a2c = r->u.g.a2c;
        int j = 0;
        while (j < nwarm_outs && !(warm_outs[j].omap == fi->out_mask && !memcmp(&warm_outs[j].s, &o, sizeof o))) j++;
        if (j == nwarm_outs) {
            warm_outs = realloc(warm_outs, sizeof *warm_outs * (size_t)(nwarm_outs + 1));
            warm_outs[nwarm_outs++] = (WarmOut){fi->out_mask, o, 0};
        }
        warm_outs[j].count++;
    }
}

static VkShaderModule warm_module(const ShaderInfo *si, int stage, VkBindingInfo *binds, int *nbinds, int max) {
    size_t n = 0;
    char *fixed = fixed_source(si, stage);  // (the same source as stage_build: else the precompiled library never matches)
    uint32_t *spv = vk_glsl_to_spirv(fixed ? fixed : si->msl, stage, "warm", &n);
    free(fixed);
    if (!spv) return VK_NULL_HANDLE;
    *nbinds += vk_reflect(spv, n, binds + *nbinds, max - *nbinds);
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    return m;
}

// (precompile.c) a vertex or fragment shader's libraries into the precompiled shaders' cache, the usual variants:
// vertex shaders filled, with and without depth clamp (shadow maps); fragment shaders single-sampled. Nothing kept.
bool vk_pso_warm_stage(const ShaderInfo *si, int stage) {
    VkPipelineCache cache = vk_precompiled_cache();
    if (!cache) return false;
    StageBuild b;
    memset(&b, 0, sizeof b);
    b.si = si;  // (stage_layouts reads it: a motion vector variant's layout has the push constants)
    b.m = warm_module(si, stage, b.binds, &b.nbinds, MAX_BIND);
    if (!b.m) return false;
    stage_layouts(&b, stage);
    bool ok = true;
    static const int vs_variants[] = {2, 3}, fs_variants[] = {0};
    const int *vv = stage == STAGE_VERTEX ? vs_variants : fs_variants;
    int nv = stage == STAGE_VERTEX ? (g_vk.depth_clamp ? 2 : 1) : 1;
    for (int i = 0; i < nv; i++) {
        VkPipeline p = gpl_shader_lib(b.m, stage, b.lib_layout, vv[i], cache, false);
        if (p) vk_destroy_pipeline(p);
        else ok = false;
    }
    vkDestroyPipelineLayout(g_vk.dev, b.lib_layout, NULL);
    vkDestroyDescriptorSetLayout(g_vk.dev, b.set_layout, NULL);
    vkDestroyShaderModule(g_vk.dev, b.m, NULL);
    return ok;
}

static _Atomic int cs_compiled;  // (setup's compute programs that the cache didn't have, or that the driver said nothing of)
int vk_compute_compiled(void) { return atomic_load(&cs_compiled); }
bool vk_pso_warm_compute(const ShaderInfo *si, const uint32_t local[3]) {
    VkBindingInfo binds[MAX_BIND];
    int nb = 0;
    VkShaderModule m = warm_module(si, STAGE_COMPUTE, binds, &nb, MAX_BIND);
    if (!m) return false;
    VkDescriptorSetLayout sl[2] = {0};
    VkPipelineLayout l = make_layout(binds, nb, sl, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0, false, false);
    VkSpecializationMapEntry me[4] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {GATHER_BIAS_ID, 12, 4}};
    struct { uint32_t local[3]; float bias; } sd = {{local[0], local[1], local[2]}, vk_gather_bias()};
    VkSpecializationInfo spec = {4, me, sizeof sd, &sd};
    VkPipelineCreationFeedback fb = {0};
    VkPipelineCreationFeedbackCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
                                                .pPipelineCreationFeedback = &fb};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .pNext = g_vk.amd_proprietary ? NULL : &fci,  // (as in pipeline_create: not asked of AMD's own driver)
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = l};
    VkPipeline p;
    uint64_t mlk = mvk_modules_lock(m, VK_NULL_HANDLE);
    bool ok = vk_create_compute_pipelines(g_vk.pcache, 1, &ci, &p) == VK_SUCCESS;
    mvk_modules_unlock(mlk);
    extern void vk_pipeline_cache_note(bool hit);
    if (ok) vk_pipeline_cache_note(false);
    if (ok && !(fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT)) atomic_fetch_add(&cs_compiled, 1);
    if (ok) vk_destroy_pipeline(p);
    vkDestroyPipelineLayout(g_vk.dev, l, NULL);
    vkDestroyDescriptorSetLayout(g_vk.dev, sl[0], NULL);
    vkDestroyShaderModule(g_vk.dev, m, NULL);
    return ok;
}

bool vk_pso_warm(const ShaderInfo *vi, const ShaderInfo *fi, const uint8_t attr_kind[32]) {
    pthread_once(&warm_outs_once, warm_outs_init);
    VkBindingInfo binds[MAX_BIND * 2];
    int nb = 0;
    VkShaderModule v = warm_module(vi, STAGE_VERTEX, binds, &nb, MAX_BIND), f = warm_module(fi, STAGE_FRAGMENT, binds, &nb, MAX_BIND * 2);
    bool ok = false;
    if (v && f) {
        VkDescriptorSetLayout sl[2] = {0};
        VkPipelineLayout l = make_layout(binds, nb, sl, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                         (vi->mvec || fi->mvec) | (vi->rt_cap ? 2 : 0), fi->hdr);
        PipeState s;
        memset(&s, 0, sizeof s);
        for (int a = 0; a < 32; a++) {  // (one buffer, 16 bytes an attribute: the layout does not matter)
            if (!((vi->attr_mask >> a) & 1)) continue;
            int k = attr_kind[a];
            s.attr_mask |= 1u << a;
            s.attr_fmt[a] = k == 0 ? VK_FORMAT_R32G32B32A32_SFLOAT : k == 1 || k == 3 ? VK_FORMAT_R32G32B32A32_SINT
                                                                                        : VK_FORMAT_R32G32B32A32_UINT;
            s.attr_off[a] = 16u * (uint32_t)a;
        }
        if (s.attr_mask) { s.used_streams = 1; s.stride[0] = 512; }
        s.topo_class = 2;
        s.poly_fill = 1;
        const WarmOut *best = NULL;
        for (int i = 0; i < nwarm_outs; i++)
            if (warm_outs[i].omap == fi->out_mask && (!best || warm_outs[i].count > best->count)) best = &warm_outs[i];
        if (best) {
            PipeState o = best->s;
            s.ncolor = o.ncolor; memcpy(s.color, o.color, sizeof s.color);
            s.depth = o.depth; s.stencil = o.stencil; s.samples = o.samples ? o.samples : 1;
            s.blend_on = o.blend_on; memcpy(s.blend, o.blend, sizeof s.blend); memcpy(s.write_mask, o.write_mask, sizeof s.write_mask);
            s.a2c = o.a2c;
        } else {
            s.samples = 1;
            s.depth = VK_FORMAT_D32_SFLOAT;
            for (int rt = 0; rt < 8; rt++) {
                if (!((fi->out_mask >> (rt * 4)) & 0xF)) continue;
                s.ncolor = (uint32_t)rt + 1;
                s.color[rt] = VK_FORMAT_R8G8B8A8_UNORM;
                s.write_mask[rt] = 0xF;
            }
        }
        VkPipeline p;
        ok = create_pipeline_in(&s, v, f, l, g_vk.pcache, 0, &p) == VK_SUCCESS;
        if (ok) vk_destroy_pipeline(p);
        vkDestroyPipelineLayout(g_vk.dev, l, NULL);
        for (int i = 0; i < 2; i++) vkDestroyDescriptorSetLayout(g_vk.dev, sl[i], NULL);
    }
    if (v) vkDestroyShaderModule(g_vk.dev, v, NULL);
    if (f) vkDestroyShaderModule(g_vk.dev, f, NULL);
    return ok;
}

static void pso_start(void) {  // the list read, and its pre-warm started
    if (atomic_load(&pso_stopped)) return;
    pso_load();
    // (without the translation cache, draws translate anew and never meet what the pre-warm loads)
    if (!pso_nrecs || getenv("SAVAGEWIND_NO_SHADER_WARM") || getenv("SAVAGEWIND_NO_XLATE_CACHE") || maxwell_translation_uncacheable())
        return;
    if (!pipe_left_load()) return;
    atomic_store(&pso_left, 0);
    // most of the CPU (as run_job), leaving some to the game booting meanwhile
    int n = plat_cpu_count() - 4;
    if (n < 2) n = 2;
    if (n > 16) n = 16;
    pso_t0 = SDL_GetTicksNS();
    pso_mem0 = plat_memory_free();
    cache_pack_reads(&pso_reads0, &pso_reads0_ns);
    atomic_store(&pso_next, 0);
    atomic_store(&pso_finished, 0);
    atomic_store(&pso_built, 0);
    atomic_store(&pso_found, 0);
    atomic_store(&pso_skipped, 0);
    atomic_store(&pso_workers, n);
    atomic_store(&pso_running, true);
    LOG("[pso] pre-warm: %d pipelines on up to %d threads\n", pso_nrecs, n);
    // A worker can finish before the next one starts. Give back a failed start's slot here, or play
    // and --precompile-shaders wait forever for a thread that will never call pso_worker_done.
    for (int i = 0; i < n; i++) {
        pthread_t t;
        int err = pthread_create(&t, NULL, pso_worker, NULL);
        if (!err) pthread_detach(t);
        else {
            LOG("[pso] could not start a pre-warm thread (pthread_create: %d)\n", err);
            pso_worker_done();
        }
    }
}

static void pso_init(void) {
    vk_cache_cleanup();
    // (where setup makes the pipelines in a process of its own, precompile.c apart_run, the pre-warm comes after them, in
    //  that process first: here it would compile them all before setup, and a crash end this one)
    if (vk_prewarm_later()) pso_load();
    else pso_start();
}

// A pre-warm still building (main.c's --precompile-shaders waits for it: exiting under its workers tore the device
// down beneath them, a crash on MoltenVK)
bool vk_pso_prewarm_running(void) { return atomic_load(&pso_running); }

// (before exit: device.c's close gate, main.c, the start screen) The pre-warm stopped for good and waited for: its
// workers build pipelines on the device, and libraries that registered exit handlers after ours (the validation layer,
// as pipelines are made) tear down under them first. Each worker ends after the pipeline it is building. 3 s at most in
// all, for a compile the driver never gives back: the process is ended anyway then.
void vk_pso_prewarm_stop(void) {
    atomic_store(&pso_stopped, true);
    static _Atomic int waited;
    while (atomic_load(&pso_running) && atomic_fetch_add(&waited, 5) < 3000) SDL_Delay(5);
}

// precompile.c, once the pipeline seed's records have joined the list in this process: the start screen's
// precompilation runs after vk_exec_init read the list (at the window's creation), so the pre-warm of this start never
// saw them, and the first boot after the setup would link every seeded pipeline where first drawn, as if there were
// no seed, with only the next start pre-warming them. So the list is read again, as the file is now, and pre-warmed.
// A pre-warm still going (a long list, the precompilation run again right after the start) is left to finish: the
// next start takes the seed's records.
void vk_pso_rewarm(void) {
    if (atomic_load(&pso_running)) return;
    pthread_mutex_lock(&pso_lock);
    bool again = pso_npend == 0;  // (records vk_pso_flush could not write stay pending and known: the file lacks them)
    if (again) {
        free(pso_recs);
        pso_recs = NULL;
        pso_nrecs = 0;
        free(pso_known);
        pso_known = NULL;
        pso_known_cap = pso_known_n = 0;
        pso_loaded = false;
    }
    pthread_mutex_unlock(&pso_lock);
    if (again) pso_start();
}

// device.c, once per frame presented: whether this frame waits for the pre-warm (it looks like gameplay and the
// pre-warm is still going), and the wait itself in steps of ms (true once done; done: the part built).
bool vk_pso_wait_needed(void) {
    static uint64_t mark;
    uint64_t d = cum_draws - mark;
    mark = cum_draws;
    return atomic_load(&pso_running) && !atomic_load(&pso_stopped) && d >= PSO_WAIT_DRAWS;
}

bool vk_pso_wait(int ms, float *done) {
    for (int t = 0; t < ms && atomic_load(&pso_running) && !atomic_load(&pso_stopped); t += 5) SDL_Delay(5);
    *done = pso_nrecs ? (float)atomic_load(&pso_finished) / (float)pso_nrecs : 1.0f;
    return !atomic_load(&pso_running) || atomic_load(&pso_stopped);  // (the frame that waits holds the lock the close needs)
}

// (opt disp_free) Between two dispatches with nothing else in between, the barrier below orders the earlier ones
// before the next. BOTW's chains look like independent batches (per-thread entries of their own storage buffers, no
// atomics), so a dispatch whose memory is apart from what every dispatch since the last barrier touches goes without
// one. What a dispatch may touch: the constant buffers in its hardware slots (as bound; unsized, 128 KB: past anything
// cbuf_info binds), and through global memory the pointers it can read in c0's tables (cbuf_info: 0x210 + 16 * i the
// constant buffers the compiler reads through global memory, BOTW's 0x270-0x2d0; 0x310 + 16 * i the storage buffers),
// each up to the size beside it, written where the shader stores. A shader that reads global memory but none of those
// rows, or a pointer there without a size, is not bounded: a barrier before it and the next one. (Pointers a shader
// could load from memory or hold as immediates are not seen: NVN's compiler takes storage and constant buffers from
// c0.) Value n >= 2: global memory reached n - 1 KB past its size (BOTW's HUD text reads past its storage buffer,
// gsnap_info). Any barrier, pass or copy in between empties the set (barr.after_dispatch). Render thread.
typedef struct { uint64_t lo, hi; bool w; } DfRange;
#define DF_MAX 256
#define DF_ONE 50  // (18 slots, 16 + 16 table rows)
static DfRange df_set[DF_MAX];  // what the dispatches since the last barrier touch
static int df_n = -1;  // (-1: not kept - the switch was off or changed, or a dispatch not bounded: a barrier next)
static int df_val;  // (the switch's value df_set was kept under)
static bool df_row(const ShaderInfo *si, int row) {  // the shader reads vec4 row of c0
    return (si->cbuf_rows_all & 1) || ((si->cbuf_rows[0][row >> 6] >> (row & 63)) & 1);
}
static int df_ranges(const ShaderInfo *si, uint64_t pad, DfRange *o) {  // ranges in o, or -1: not bounded
    int n = 0;
    for (uint32_t m = si->cbuf_mask >> 3; m; m &= m - 1) {  // (cbuf k is bound slot k - 3)
        int i = __builtin_ctz(m);
        if (i >= 18) break;
        Range r = st.ubuf[5][i];
        if (r.addr) o[n++] = (DfRange){r.addr, r.addr + (r.size ? r.size : 0x20000), false};
    }
    if (!si->uses_gmem) return n;
    bool any = false;
    for (int i = 0; i < 32; i++) {  // (rows 0x21-0x30 constant buffers, 0x31-0x40 storage buffers)
        if (!df_row(si, 0x21 + i)) continue;
        any = true;
        Range r = i < 16 ? st.ubuf[5][i] : st.sbuf[5][i - 16];
        if (!r.addr) continue;
        if (!r.size) return -1;
        o[n++] = (DfRange){r.addr, r.addr + r.size + pad, i >= 16 && si->writes_gmem};
    }
    return any ? n : -1;
}
static bool df_apart(const DfRange *o, int n) {  // o reads nothing the set writes, and writes nothing it touches
    for (int i = 0; i < n; i++)
        for (int j = 0; j < df_n; j++)
            if ((o[i].w || df_set[j].w) && o[i].lo < df_set[j].hi && df_set[j].lo < o[i].hi) return false;
    return true;
}

static void wait_built(_Atomic int *state);
static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    snap_reason = "compute"; snapshots_invalidate(NULL);
    if (!st.program || !gx || !gy || !gz) return;
    CsProg *cp = compute_program(st.program);
    // (asynchronous shaders) a dispatch waits for its pipeline instead of being skipped: what a compute shader writes
    // (skinning, particles, culling results) the game may read for good, and there are few of them (72 in BOTW)
    if (cp && atomic_load(&cp->p.state) == 0) wait_built(&cp->p.state);
    if (!cp || atomic_load(&cp->p.state) != 1) { stat_skipped++; return; }
    gw_check((const uint32_t[6]){0, 0, 0, 0, 0, cp->si->cbuf_mask}, false, 0, 0);
    contact_flush();
    vk_end_pass();
    depth_twin_flush();
    VkCommandBuffer cb = vk_cmd();
    // Right after another dispatch (BOTW runs chains of ~40 single-group ones a frame, reductions each reading the
    // last one's results: 0.6 ms of an RTX 3060, 1.3-1.6 ms of the Steam Deck's GPU), a compute-to-compute barrier
    // keeps them in order without the full barrier's flush of every cache (on AMD the whole L2). Anything else in
    // between (a pass, a copy: their full barriers) takes the full one as before. SAVAGEWIND_VK_DISPATCH_CHAIN=0: always
    // the full barrier.
    static int chain = -1;
    if (chain < 0) chain = !getenv("SAVAGEWIND_VK_DISPATCH_CHAIN") || atoi(getenv("SAVAGEWIND_VK_DISPATCH_CHAIN"));
    int dfv = OPT_VAL(DISP_FREE), dn = -1;  // (opt disp_free: see df_ranges)
    DfRange dr[DF_ONE];
    if (dfv != df_val) df_val = dfv, df_n = -1;
    if (dfv) dn = df_ranges(cp->si, dfv > 1 ? (uint64_t)(dfv - 1) << 10 : 0, dr);
    bool plan = gsnap_cs_w_plan(cp->si);
    bool freed = !plan && chain && barr.after_dispatch && dn >= 0 && df_n >= 0 && df_n + dn <= DF_MAX && df_apart(dr, dn);
    if (freed) {
        stat_disp_free++;
    } else if (chain && barr.after_dispatch) {
        VkPipelineStageFlags2 src_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, dst_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        VkAccessFlags2 src_access = VK_ACCESS_2_SHADER_WRITE_BIT;
        VkAccessFlags2 dst_access = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT;
        if (maxwell_gmem_snap_w) {
            src_stage |= VK_PIPELINE_STAGE_2_COPY_BIT;
            dst_stage |= VK_PIPELINE_STAGE_2_COPY_BIT;
            src_access |= VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
            dst_access |= VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
        }
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = src_stage,
                               .srcAccessMask = src_access, .dstStageMask = dst_stage, .dstAccessMask = dst_access};
        rec_CmdPipelineBarrier2(cb, &(VkDependencyInfo){.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                                        .pMemoryBarriers = &mb});
        stat_chain_barriers++;
        df_n = 0;
    } else {
        vk_full_barrier(cb);
        df_n = 0;
    }
    if (dn < 0) df_n = -1;
    else memcpy(df_set + df_n, dr, (size_t)dn * sizeof dr[0]), df_n += dn;
    gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u)", gx, gy, gz, cp->local[0], cp->local[1], cp->local[2]);
    ck_mark(cb, "dispatch", gx, gy, gz, 0, 0, st.program->stages[5].code_addr);
    dl_note("dispatch %ux%ux%u cs %llx gmem %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    if (g_debug_frame) {
        LOG("[dispatch] %ux%ux%u cs %llx gmem %d cb %#x sbuf:", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr,
            cp->si->uses_gmem, cp->si->cbuf_mask);
        for (int i = 0; i < 16; i++)
            if (st.sbuf[5][i].addr) LOG(" %d=%llx+%llu", i, (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
        LOG("\n");
    }
    fbk.n = 0;
    gsnap_cs_prepare(cp->si);
    VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL, NULL, NULL);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    rec_CmdDispatch(cb, gx, gy, gz);
    stat_dispatches++;
    if (plan) {
        if (gsnap_cs_check_on()) {
            gsnap_cs_check_copy(cb);
            ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL, NULL, NULL);
            rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
            rec_CmdDispatch(cb, gx, gy, gz);
            gsnap_cs_check_inplace(cb);
        } else {
            gsnap_cs_finish(cb);
        }
    }
    barr.after_dispatch = true;
    barr.chunk_draws++;
    if (cp->si->writes_gmem) {
        if (ENV_ONCE("SAVAGEWIND_LOG_HOLD")) {
            LOG("[hold] frame %llu draw %llu: cs %llx sbuf:", (unsigned long long)renderer_present_count(),
                (unsigned long long)stat_draws, (unsigned long long)st.program->stages[5].code_addr);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr) LOG(" %llx+%llx", (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
            LOG(" ubuf:");  // (the ones it reads: hardware slots, and c0 table rows through global memory)
            for (int i = 0; i < 18; i++)
                if (st.ubuf[5][i].addr && (((cp->si->cbuf_mask >> (i + 3)) & 1) || (cp->si->uses_gmem && i < 16 && df_row(cp->si, 0x21 + i))))
                    LOG(" %llx+%llx", (unsigned long long)st.ubuf[5][i].addr, (unsigned long long)st.ubuf[5][i].size);
            LOG("%s\n", freed ? " free" : "");
        }
        gw_note(5);
    }
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);

// (debugging) SAVAGEWIND_DEBUG_PICK=<x>,<y>[;<x>,<y>...] (up to 4 points, first-target pixels): in a debug frame each
// draw copies those pixels of its first target afterwards (its own pass), and vk_pick_report logs, per point, the
// draws that changed it ("[pick]"): the last one is what the frame shows there. SAVAGEWIND_DEBUG_PICK_RT=<i>: target i
// of each pass instead of the first (a G-buffer's albedo, say), skipping passes that have none.
typedef struct { uint64_t vs, fs, hash; void *img; uint32_t w, h, fmt, no; } PickRec;
static struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; int n, npt, on, rt; int pt[4][2]; uint32_t draws; PickRec rec[4096]; } pick = {.on = -1};

static void pick_after_draw(void) {
    if (pick.on < 0) {
        pick.on = 0;
        for (const char *e = getenv("SAVAGEWIND_DEBUG_PICK"); e && *e && pick.npt < 4;) {
            if (sscanf(e, "%d,%d", &pick.pt[pick.npt][0], &pick.pt[pick.npt][1]) != 2) break;
            pick.npt++;
            e = strchr(e, ';');
            if (e) e++;
        }
        pick.on = pick.npt > 0;
        const char *rt = getenv("SAVAGEWIND_DEBUG_PICK_RT");
        pick.rt = rt ? atoi(rt) : 0;
        if (pick.rt < 0 || pick.rt > 7) pick.rt = 0;
    }
    pick.draws++;
    const int t = pick.rt;
    if (!pick.on || st.rt.ncolor <= t || !st.rt.color[t] || !st.rt.color[t]->backend || pick.n >= 4096) return;
    TexBackend *b = st.rt.color[t]->backend;
    if ((b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || b->samples > 1 || b->width < 64) return;
    if (!pick.buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096 * 4 * 16, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &pick.buf, &pick.mem, &info));
        pick.ptr = info.pMappedData;
    }
    uint32_t layer = st.rt.has_cview[t] && (st.rt.cview[t].setmask & 2) ? st.rt.cview[t].min_layer : 0;
    uint32_t level = st.rt.has_cview[t] && (st.rt.cview[t].setmask & 1) ? st.rt.cview[t].base_level : 0;
    if (level >= b->levels || layer >= b->layers) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    for (int k = 0; k < pick.npt; k++) {
        uint32_t x = (uint32_t)pick.pt[k][0] * b->width / 1600 >> level, y = (uint32_t)pick.pt[k][1] * b->height / 900 >> level;
        memset(pick.ptr + ((size_t)pick.n * 4 + k) * 16, 0, 16);
        if (x >= level_extent(b->width, level) || y >= level_extent(b->height, level)) continue;
        VkBufferImageCopy c = {.bufferOffset = ((VkDeviceSize)pick.n * 4 + k) * 16,
                               .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1},
                               .imageOffset = {(int32_t)x, (int32_t)y, 0}, .imageExtent = {1, 1, 1}};
        rec_CmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, pick.buf, 1, &c);
    }
    PickRec *r = &pick.rec[pick.n++];
    r->vs = st.program->stages[0].code_addr;
    r->fs = st.program->stages[1].code_addr;
    r->hash = g_cur_fs_hash;
    r->img = (void *)b->image;
    r->w = b->width; r->h = b->height; r->fmt = st.rt.color[t]->format; r->no = pick.draws;
}

void vk_pick_report(void) {
    if (!pick.n) return;
    renderer_flush();
    for (int k = 0; k < pick.npt; k++) {
        LOG("[pick] point %d (%d,%d of 1600x900): draws that changed it\n", k, pick.pt[k][0], pick.pt[k][1]);
        for (int i = 0; i < pick.n; i++) {
            const uint8_t *v = pick.ptr + ((size_t)i * 4 + k) * 16;
            int j = i - 1;  // the previous draw into the same image
            while (j >= 0 && pick.rec[j].img != pick.rec[i].img) j--;
            if (j >= 0 && !memcmp(v, pick.ptr + ((size_t)j * 4 + k) * 16, 16)) continue;
            const uint32_t *u = (const uint32_t *)v;
            LOG("[pick]   draw %u fs %llx hash %016llx vs %llx | target %ux%u f%#x [%p] | %08x %08x %08x %08x\n", pick.rec[i].no,
                (unsigned long long)pick.rec[i].fs, (unsigned long long)pick.rec[i].hash, (unsigned long long)pick.rec[i].vs,
                pick.rec[i].w, pick.rec[i].h, pick.rec[i].fmt, pick.rec[i].img, u[0], u[1], u[2], u[3]);
        }
    }
    pick.n = 0;
    pick.draws = 0;
}

// Quads / fans / polygons as a 32-bit triangle index list.
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    uint32_t *out = malloc(tris * 3 * 4 + 4);
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    return out;
}

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    // Quad strip: each quad (v0 v1 v3 v2) is the strip's two triangles (v0 v1 v2) and (v1 v2 v3), the same pixels in the
    // same order. The map's Hero's Path draws its line as one at the two nearer zooms (#441): left out, it was missing.
    case 8: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

static int lst_on = -1;  // (SAVAGEWIND_VK_LIST_STATS, see exec_list)
static void lst_draw(Prog *pr);
// With "Asynchronous shaders" on, a draw whose program or pipeline is still being built is skipped. That is fine for
// what the game draws again every frame, not for what it draws once into a texture it keeps: BOTW copies each terrain
// tile it streams in once into its layer of the height, normal and material arrays, and a skipped copy left material
// 0 (grass) there for good: green bands on the sand outside Gerudo Town, in ~3 runs of 4. The maps of the terrain
// around the camera (2D, 128-192 texels square, one per detail ring) are kept too: as the camera moves the game draws
// only the strip it uncovers, so a "drawn last frame" target still loses that strip for good when its draw is
// skipped, and a square of sand kept the previous place's material and ripples (#1470: dropping a third of their
// draws drew such squares). Draws into any target that
// doesn't follow the output scale (the scene's own targets do) wait for their build instead.
static bool draw_must_happen(void) {
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) {
        const NvnTexture *t = st.rt.color[i];
        if (!t) continue;
        const TexBackend *b = t->backend;
        if (!b || !b->scalable) return true;
    }
    return false;
}
// HDR: remember the float picture a draw (or copy) writes into the game's presented 8-bit image; present_locked uses
// it instead of the clipped copy. Any other draw into that image forgets it.
static void hdr_record_draw(Prog *pr) {
    if (!vk_hdr_game_enabled() || !st.rt.ncolor || !st.rt.color[0] || !pr || !pr->fi) return;
    NvnTexture *rt = st.rt.color[0];
    if (vk_texture_scale_group(rt) != RS_OUT) return;
    TexBackend *rb = vk_tex(rt, true);
    if (!rb || !rb->presented || rb->hdr_upgraded) return;
    VkImage src = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0;
    int n = 0;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        if (!t) continue;
        n++;
        TexBackend *b = vk_tex(t, false);
        if (b && b->hdr_upgraded && b->image && b->width == rb->width && b->height == rb->height && b->layers == 1 &&
            b->depth == 1 && b->samples == 1) {
            src = b->image, fmt = b->format, w = b->width, h = b->height;
        }
    }
    vk_hdr_record(rb->image, n == 1 ? src : VK_NULL_HANDLE, fmt, w, h);
}

static void draw_(CmdRec *r, bool indexed);
static uint64_t stat_discarded;
// Branch-free max-index scan when primitive restart is off so clang auto-vectorizes to SIMD pmax.
static uint32_t scan_max_u16(const uint16_t *s, uint32_t count, bool prim_restart, uint16_t restart, uint32_t cur) {
    if (!prim_restart) {
        uint16_t mx = cur > 0xFFFFu ? 0xFFFFu : (uint16_t)cur;
        for (uint32_t i = 0; i < count; i++)
            if (s[i] > mx) mx = s[i];
        return mx > cur ? mx : cur;
    }
    for (uint32_t i = 0; i < count; i++)
        if (s[i] > cur && s[i] != restart) cur = s[i];
    return cur;
}

static uint32_t scan_max_u32(const uint32_t *s, uint32_t count, bool prim_restart, uint32_t restart, uint32_t cur) {
    if (!prim_restart) {
        for (uint32_t i = 0; i < count; i++)
            if (s[i] > cur) cur = s[i];
        return cur;
    }
    for (uint32_t i = 0; i < count; i++)
        if (s[i] > cur && s[i] != restart) cur = s[i];
    return cur;
}

static void draw(CmdRec *r, bool indexed) {
    // Rasterizer discard: the primitives stop before rasterization, so nothing reaches the targets, depth, stencil or
    // occlusion queries. Its only output in NVN is transform feedback, which isn't implemented (cmdbuf.c), so the draw
    // has nothing left to do (a vertex shader writing storage buffers or images would be the one difference).
    if (st.rasterizer_discard) { stat_discarded++; return; }
    PROFD_T0();
    SW_ACC("exec/draw");
    draw_(r, indexed);
    PROFD_ADD(prof_draw);
}
static uint64_t prof_tp_;
// Asynchronous shaders skip a draw whose program or pipeline is still being built: fine for targets drawn every frame
// (the next frame has it), not for one drawn once and then only sampled. BOTW's pause menu blurs a capture of the
// scene once when it opens (the background stayed black) and the save dialog's picture is made once. So a draw into
// targets no pass drew in the previous frame waits for its shaders, as with synchronous shaders.
// What is safe to skip, in all: a draw into targets some pass drew in the previous frame (the scene, the G-buffer,
// shadow maps, depth pre-passes: the next frame draws them again; under an occlusion query the object counts as
// hidden for that frame), feedback-loop draws included. What waits: one-shot targets (here), texture arrays, 3D and
// cube textures the game fills once (draw_must_happen), every compute dispatch (dispatch_compute: its writes may be
// read for good), and the runtime's own pipelines (present, blits, clears: made synchronously). The "skip when the
// pass's targets were rendered in the previous frame, wait otherwise" rule and the inline link of ready stages
// (link_now) follow TotK Recomp's TOTK_PIPE_SKIP (Valiantsin Dzerakh, MIT: third_party/totk-pc-recomp/LICENSE),
// written here in this runtime's own terms.
static bool one_shot_target(void) {
    uint64_t now = renderer_present_count();
    NvnTexture *ts[9];
    int n = 0;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i]) ts[n++] = st.rt.color[i];
    if (!n && st.rt.depth) ts[n++] = st.rt.depth;
    for (int i = 0; i < n; i++) {
        TexBackend *b = ts[i]->backend;
        uint64_t last = !b ? 0 : b->drawn_frame == now ? b->prev_drawn : b->drawn_frame;
        if (last + 1 < now) return true;
    }
    return false;
}

// Draws into one-shot targets (alpha3-glitches) or targets that don't follow the output scale (terrain tiles:
// region-tests; the terrain's maps around the camera: #1470) wait for their program or pipeline instead of being skipped while it builds.
// Asynchronous shaders, a pipeline whose stages' libraries are built already (the precompiled shaders', or a draw's
// before): the draw links it here, now, instead of skipping a frame for a job that takes a fraction of a millisecond
// (graphics pipeline libraries link without compiling; 0.2 ms each measured on the Steam Deck's RADV). Up to
// SAVAGEWIND_PIPE_LINK_MS (default 3) per presented frame: a burst of hundreds of new pipelines (an area streamed in,
// a fight) links that much here and hands the rest to the workers, skipping their draws until built, so no frame
// stalls on them - where a first boot linked 236 pipelines in one 109 ms frame. A stage library still to compile
// (5-50 ms) always goes to a worker. SAVAGEWIND_PIPE_LINK_MS=0: every build on a worker, as before.
static void build_pipeline(void *arg);
static bool link_now(Pipe *pp, bool must_happen) {
    static int64_t budget = -1;
    if (budget < 0) budget = (getenv("SAVAGEWIND_PIPE_LINK_MS") ? atoi(getenv("SAVAGEWIND_PIPE_LINK_MS")) : 3) * 1000000ll;
    const Prog *pr = pp->k.prog;
    const PipeState *s = &pp->k.s;
    const StageBuild *v = pr->stages.v, *f = pr->stages.f;
    if (budget <= 0 || !g_vk.gpl || s->feedback || !v || !f) return false;
    int vv = (s->depth_clamp ? 1 : 0) | (s->poly_fill ? 2 : 0), fv = (samples_log2(s->samples) << 1) | (s->a2c ? 1 : 0);
    if (vv >= 8 || fv >= 8 || !atomic_load(&v->lib[vv]) || !atomic_load(&f->lib[fv])) return false;
    static uint64_t frame, spent;
    uint64_t now = renderer_present_count();
    if (now != frame) { frame = now; spent = 0; }
    if (!must_happen && spent >= (uint64_t)budget) return false;
    uint64_t t0 = SDL_GetTicksNS();
    build_pipeline(pp);
    uint64_t dt = SDL_GetTicksNS() - t0;
    spent += dt;
    stat_links_now++;
    // What a link costs here, logged once: the budget is checked before a link, so it holds only while links are
    // quick (#818: frames of 100-150 ms with 30-90 links on AMD's Windows driver; an RX 6700 XT measured 0.02 ms)
    static uint64_t n_links, ns_links;
    if (n_links < 16 && (n_links++, ns_links += dt, n_links == 16))
        LOG("[pso] linking on the render thread: %.2f ms a pipeline\n", ns_links / 16 / 1e6);
    return true;
}

// The first 2 ms are spent spinning: most of these builds take microseconds (a program whose modules are already built,
// a pipeline link), and a sleep costs at least a millisecond each. #707: after three hours of play, ~40 such waits a
// frame on draws into array textures held the game at 12 fps, with nothing compiled.
static void wait_built(_Atomic int *state) {  // (0 building: until built or failed, 5 s at most)
    if (atomic_load(state) != 0 || sync_shaders()) return;
    uint64_t t0 = SDL_GetTicksNS();
    while (atomic_load(state) == 0 && SDL_GetTicksNS() - t0 < 5000000000ull) {
        if (job_run_one()) continue;
        if (SDL_GetTicksNS() - t0 < 2000000ull) { SDL_CPUPauseInstruction(); continue; }
        SDL_Delay(1);
    }
    stat_build_waits++;
    perfcount_add(PC_BUILD_WAITS, 1);
    perfcount_add(PC_BUILD_WAIT_NS, SDL_GetTicksNS() - t0);
}

#include "rt_spike.h"
// (SAVAGEWIND_RT_SPIKE, rt_spike.c) a draw of the scene's passes or of a shadow map, described for the ray tracing
// measurement: its mesh, how many triangles, what its vertex shader reads besides the mesh.
static void rt_spike_hook(Prog *pr, CmdRec *r, bool indexed) {
    static NvnTexture *gb[8], *gb_depth;
    uint64_t frame = renderer_present_count();
    int slot = rt_spike_slot(frame);
    uint8_t dg = st.rt.depth ? vk_texture_scale_group(st.rt.depth) : 0;
    int ncol = 0;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) ncol += st.rt.color[i] != NULL;
    uint64_t count = r->x[2];
    uint8_t pass = 0;
    if (dg == RS_SHADOW) pass = 4;
    else if (dg == RS_SCENE && st.ds[0] && count > 6) pass = ncol >= 2 ? 1 : ncol == 1 ? 2 : 3;
    if (slot == 1) {  // what reads the shadow maps and the G-buffer, and into what
        if (pass == 1) {
            char buf[200];
            int o = snprintf(buf, sizeof buf, "G-buffer targets:");
            for (int i = 0; i < st.rt.ncolor && i < 8; i++) {
                gb[i] = st.rt.color[i];
                if (st.rt.color[i]) o += snprintf(buf + o, sizeof buf - (size_t)o, " %d: fmt %#x %ux%u;", i, st.rt.color[i]->format, st.rt.color[i]->width, st.rt.color[i]->height);
            }
            gb_depth = st.rt.depth;
            snprintf(buf + o, sizeof buf - (size_t)o, " depth fmt %#x", st.rt.depth->format);
            rt_spike_note(0, buf);
        }
        uint32_t gmask = 0, smask = 0;
        NvnTexture *sh = NULL;
        for (int i = 0; i < pr->fi->ntex; i++) {
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            if (!t) continue;
            if (vk_texture_scale_group(t) == RS_SHADOW || vk_is_shadow_copy(t)) { sh = t; smask |= vk_is_shadow_copy(t) ? 2 : 1; }
            for (int k = 0; k < 8; k++) if (gb[k] && t == gb[k]) gmask |= 1u << k;
            if (gb_depth && t == gb_depth) gmask |= 0x100;
        }
        if (smask || gmask) {
            NvnTexture *o0 = NULL;
            for (int i = 0; i < st.rt.ncolor && i < 8 && !o0; i++) o0 = st.rt.color[i];
            if (!o0) o0 = st.rt.depth;
            char buf[200];
            int o = snprintf(buf, sizeof buf, "pass %d, %d targets (0: fmt %#x %ux%u), %s", pass, ncol, o0 ? o0->format : 0,
                             o0 ? o0->width : 0, o0 ? o0->height : 0, count <= 6 ? "full screen" : "mesh");
            if (smask) o += snprintf(buf + o, sizeof buf - (size_t)o, "; reads shadow %s%s fmt %#x %ux%ux%u target %u", smask & 1 ? "map" : "",
                                     smask & 2 ? " copy" : "", sh->format, sh->width, sh->height, sh->depth, sh->target);
            if (gmask) snprintf(buf + o, sizeof buf - (size_t)o, "; reads G-buffer targets %#x", gmask);
            rt_spike_note(g_cur_fs_hash, buf);
        }
    }
    if (!pass) return;
    uint32_t topo = (uint32_t)r->x[0];
    uint32_t tris = topo == 4 ? (uint32_t)(count / 3) : topo == 5 || topo == 6 || topo == 8 ? (uint32_t)(count > 2 ? count - 2 : 0) : topo == 7 ? (uint32_t)(count / 2) : 0;  // (NVN: 4 triangles, 5 strip, 6 fan, 7 quads, 8 quad strip)
    uint32_t inst = (uint32_t)(indexed ? r->x[6] : r->x[4]);
    if (!inst) inst = 1;
    uint64_t skey = 0, in_hash = 0;
    uint8_t flags = 0;
    uint32_t vs_streams = 0;
    for (uint32_t m = pr->vi->attr_mask & 0xFFFF & ((1u << (st.nattrib < 16 ? st.nattrib : 16)) - 1); m; m &= m - 1)
        vs_streams |= 1u << ((st.attrib[__builtin_ctz(m)] >> 8) & 0x1F);
    for (uint32_t m = vs_streams & 0xFFFF; m; m &= m - 1) {
        int s = __builtin_ctz(m);
        if (s >= st.nstream || !st.vbuf[s].addr) continue;
        if (!st.stream[s][1]) skey = mvec_mix(skey, st.vbuf[s].addr);
        else {
            flags |= RT_SPIKE_INSTANCED;
            if (slot >= 0) {
                uint64_t n = (uint64_t)st.stream[s][0] * ((inst + st.stream[s][1] - 1) / st.stream[s][1]);
                if (n > st.vbuf[s].size) n = st.vbuf[s].size;
                if (n > 0x10000) n = 0x10000;
                in_hash = mvec_mix(in_hash, vk_hash_bytes((const void *)(uintptr_t)st.vbuf[s].addr, n));
            }
        }
    }
    if (inst > 1) flags |= RT_SPIKE_INSTANCED;
    for (uint32_t m = (uint32_t)(pr->vi->cbuf_mask >> 3) & 0x3FFF; m; m &= m - 1) {
        int k = 3 + __builtin_ctz(m);
        Range u = st.ubuf[0][k - 3];
        if (!u.addr) continue;
        uint64_t size = pr->vi->cbuf_size[k] ? pr->vi->cbuf_size[k] : 256;
        if ((pr->vi->cbuf_dynamic & (1u << k)) && u.size) size = u.size > 0x10000 ? 0x10000 : u.size;
        if (size > u.size && u.size) size = u.size;
        if (size >= 2048) flags |= RT_SPIKE_SKINNED;
        if (k != 3 && slot >= 0) in_hash = mvec_mix(in_hash, vk_hash_bytes((const void *)(uintptr_t)u.addr, size));
    }
    if (pr->vi->ntex) flags |= RT_SPIKE_VS_TEX;
    for (int i = 0; i < pr->vi->ntex && !(flags & RT_SPIKE_VS_DRAWN_TEX); i++) {
        NvnTexture *et = shader_texture_object(0, &pr->vi->tex[i]);
        if (et && et->backend && ((TexBackend *)et->backend)->gpu_owned) flags |= RT_SPIKE_VS_DRAWN_TEX;
    }
    if (pr->fi->uses_discard) flags |= RT_SPIKE_DISCARD;
    if (st.color_state[0] & 1) flags |= RT_SPIKE_BLEND;
    if (st.ds[1]) flags |= RT_SPIKE_DEPTH_WRITE;
    uint64_t ikey = mvec_mix(mvec_mix(indexed ? r->x[3] : skey, indexed ? (uint64_t)(uint32_t)r->x[4] : r->x[1]), count << 8 | topo);
    uint64_t geo = mvec_mix(ikey, skey);
    uint32_t verts = (uint32_t)count;
    if (!rt_spike_geo_known(geo, &verts)) {
        if (indexed && r->x[3]) {
            uint32_t lo = ~0u, hi = 0;
            for (uint64_t k = 0; k < count; k++) {
                uint32_t v = r->x[1] == 0 ? ((const uint8_t *)(uintptr_t)r->x[3])[k] : r->x[1] == 1 ? ((const uint16_t *)(uintptr_t)r->x[3])[k]
                                          : ((const uint32_t *)(uintptr_t)r->x[3])[k];
                if (v == 0xFFFFFFFFu || (r->x[1] == 1 && v == 0xFFFF)) continue;  // (a restart index)
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
            verts = hi >= lo ? hi - lo + 1 : 0;
        }
    }
    rt_spike_geo(geo, tris, verts, frame);
    RtSpikeDraw *d = rt_spike_draw(slot);
    if (!d) return;
    *d = (RtSpikeDraw){.pass = pass, .flags = flags, .topo = (uint8_t)topo, .tris = tris, .inst = inst, .geo = geo, .ikey = ikey,
                       .in_hash = in_hash, .vs = st.program->stages[0].code_addr};
}

// Ray tracing (raytrace.c): the scene's depth target of the draws captured this frame, and the frame's structure built
// and checked against it before the first full-screen draw into a smaller scene target (the deferred passes, drawn at
// half size once the G-buffer is complete)
static NvnTexture *rtr_depth;
static NvnTexture *rtr_gb[8];  // (the G-buffer's colour targets of the captured draws: [5] is the scene's light buffer)
static NvnTexture *scene_composite(Prog *pr, CmdRec *r);
// (rtr_flip: the scene's targets hold the picture the other way up from the capture programs' ShaderKey flip_y, as
// measured: with it the rays match the depth buffer; rtr_dm1: their depth_minus_one)
static bool rtr_flip, rtr_dm1;
static NvnTexture *rtr_mask_tex;  // (the target of the deferred shadow pass the mask was traced for)
static void rtr_scene_flush(void) {
    if (!rtr_depth || !rtr_depth->backend) return;
    vk_end_pass();
    TexBackend *b = vk_tex(rtr_depth, true);
    static const VkComponentMapping id = {0};
    VkImageView v = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    // (the traced shadow mask: a texel a pixel of the pass about to be drawn, the game's deferred shadow at half size)
    NvnTexture *t0 = NULL;
    for (int i = 0; i < st.rt.ncolor && i < 8 && !t0; i++) t0 = st.rt.color[i];
    TexBackend *mb = t0 ? vk_tex(t0, true) : NULL;
    rtr_mask_tex = t0;
    // (reflections: the G-buffer's normals, SAVAGEWIND_RT_NORMAL=<target>)
    static int ntarget = -1;
    if (ntarget < 0) ntarget = getenv("SAVAGEWIND_RT_NORMAL") ? atoi(getenv("SAVAGEWIND_RT_NORMAL")) & 7 : 3;
    VkImageView nv = VK_NULL_HANDLE;
    if (rtr_reflections() && rtr_gb[ntarget] && rtr_gb[ntarget]->backend) {
        TexBackend *nb = vk_tex(rtr_gb[ntarget], true);
        if (nb->width == b->width && nb->height == b->height)
            nv = vk_image_view(nb, VK_IMAGE_VIEW_TYPE_2D, nb->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    VkImageView av = VK_NULL_HANDLE;  // (the albedo target: its alpha holds the gloss)
    if (nv && rtr_gb[1] && rtr_gb[1]->backend) {
        TexBackend *ab = vk_tex(rtr_gb[1], true);
        if (ab->width == b->width && ab->height == b->height)
            av = vk_image_view(ab, VK_IMAGE_VIEW_TYPE_2D, ab->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    ck_mark(vk_cmd(), "ray tracing", b->width, b->height, 0, 0, 0, 0);
    rtr_flush_albedo(av);
    rtr_flush(vk_cmd(), v, nv, b->width, b->height, mb ? mb->width : b->width / 2, mb ? mb->height : b->height / 2, rtr_flip, rtr_dm1,
              g_cur_fs_hash);
    ck_mark(vk_cmd(), "ray tracing done", b->width, b->height, 0, 0, 0, 0);
    st.rt_dirty = true;
}

// The reflections, again (raytrace.h rtr_reflect_late). rtr_gb_late: the game drew into the G-buffer after the flush.
static bool rtr_gb_late;
static bool rtr_comp_fs(uint64_t h) {
    return h == 0xf607b5ab4c2f0720ull || h == 0x83398146712c7a25ull || h == 0xa8fbe9863c41ff3bull || h == 0xec9c39a52f0aac1eull ||
           h == 0x885045460b17b7fbull || h == 0x966dae9aeabc743aull || h == 0x513a7bc28dd8faf8ull || h == 0xe107910420e44c9full ||
           h == 0x93be9efe796c375bull || h == 0x970f06ddc0d6fa0aull || h == 0xb19a04739cefe2b2ull || h == 0xdae9df4164496f40ull;
}

// The volumetric fog's light (scene_post), from the environment block the game gives those passes (fragment constant
// block 12 of 1.9.0, 624 bytes; vectors of 4 floats): 28 the way the light of the sun, or at night the moon, travels in
// the world, 29 its colour times its intensity, 30 the ambient light from above (31, from below, is the ground's: it
// made the haze grey). In the light buffer's own units, and all follow the hour and the weather as the picture does.
// The light changes from the moon to the sun at 3:05 in one frame, and the haze towards the place of the new one was lit
// at once: the far cliffs under it jumped (#1942). The old one fades out where it was (level), then the new one in.
static struct { uint64_t frame, ns; bool have; float dir[3], sun[3], air[3], from[3], level; } fog_light;
RT_ON_RESET(fog_light_reset) { fog_light.have = false; }
// (a frame or two without those passes keeps the light it had; a menu or a load does not)
static bool fog_light_now(void) { return fog_light.have && renderer_present_count() - fog_light.frame < 30; }
static void fog_light_note(void) {
    const Range *u = &st.ubuf[1][12];
    const float *f = (const float *)(uintptr_t)u->addr;
    if (!f || u->size < 128 * 4 || (fog_light.have && fog_light.frame == renderer_present_count())) return;
    float l = sqrtf(f[112] * f[112] + f[113] * f[113] + f[114] * f[114]);
    if (!(l > 1e-3f && l < 1e3f)) return;
    // (the shares of each that the haze sends on, set by eye at 7:00, 10:00, 18:30, midnight and in heavy rain)
    const float sun_share = 0.006f, sky_share = 0.45f, fade_s = 3;
    bool on = fog_light_now();  // (else a load or a menu: no fade)
    uint64_t now = plat_now_ns();
    float step = on ? fminf((float)(now - fog_light.ns) * 1e-9f, 0.1f) / fade_s : 1;
    bool moved = on && -(fog_light.dir[0] * f[112] + fog_light.dir[1] * f[113] + fog_light.dir[2] * f[114]) / l < 0.99f;
    fog_light.level = moved ? fog_light.level - step : fminf(fog_light.level + step, 1);
    if (moved && fog_light.level <= 0) moved = false, fog_light.level = 0;
    for (int k = 0; k < 3; k++) {
        if (!moved) fog_light.dir[k] = -f[112 + k] / l, fog_light.from[k] = f[116 + k] * sun_share;
        fog_light.sun[k] = fog_light.from[k] * fog_light.level;
        fog_light.air[k] = f[120 + k] * sky_share;
    }
    fog_light.ns = now;
    fog_light.frame = renderer_present_count(), fog_light.have = true;
}
static void rtr_scene_reflect(void) {
    if (!rtr_depth || !rtr_depth->backend) return;
    vk_end_pass();
    TexBackend *b = vk_tex(rtr_depth, true);
    static const VkComponentMapping id = {0};
    VkImageView v = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    static int ntarget = -1;
    if (ntarget < 0) ntarget = getenv("SAVAGEWIND_RT_NORMAL") ? atoi(getenv("SAVAGEWIND_RT_NORMAL")) & 7 : 3;
    VkImageView nv = VK_NULL_HANDLE, av = VK_NULL_HANDLE;
    if (rtr_gb[ntarget] && rtr_gb[ntarget]->backend) {
        TexBackend *nb = vk_tex(rtr_gb[ntarget], true);
        if (nb->width == b->width && nb->height == b->height)
            nv = vk_image_view(nb, VK_IMAGE_VIEW_TYPE_2D, nb->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (nv && rtr_gb[1] && rtr_gb[1]->backend) {
        TexBackend *ab = vk_tex(rtr_gb[1], true);
        if (ab->width == b->width && ab->height == b->height)
            av = vk_image_view(ab, VK_IMAGE_VIEW_TYPE_2D, ab->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    ck_mark(vk_cmd(), "ray tracing after the late draws", b->width, b->height, 0, 0, 0, 0);
    rtr_reflect_late(vk_cmd(), v, nv, av);
    ck_mark(vk_cmd(), "ray tracing done", b->width, b->height, 0, 0, 0, 0);
    st.rt_dirty = true;
}
// Map zoom blur off: switching levels, the game stops drawing the old level's tiles a frame or two before the new
// level's are in, and the map's terrain picture (2250x1080) is then the coarsest level alone (135x135 tiles enlarged
// many times): a blocky flash, which the blur hid. The game draws a coarsest-level tile under every place in view and
// a finer one over each that is in (a closest-level tile, 3000 pixels or more, over up to four). A picture is taken as
// whole when the finer tiles cover as many places as the coarsest, or when the counts have stayed the same for three
// frames (at the widest levels the finer ones never cover the whole view). The last whole picture is kept here and
// put back on the frames where the finer cover fell to under half of that picture's, for at most MAP_HOLD_MAX in a
// row: the gap itself, not the tiles coming in afterwards (the game's own look, a few places at the edges).
enum { MAP_HOLD_MAX = 8 };
static struct { VkImage img; VmaAllocation mem; uint64_t serial; VkFormat format; uint32_t w, h; bool valid; } map_hold;
static void map_hold_copy(TexBackend *b, bool save) {
    if (map_hold.img && (map_hold.serial != b->serial || map_hold.format != b->format || map_hold.w != b->width ||
                         map_hold.h != b->height)) {
        vk_defer_image(map_hold.img, map_hold.mem);
        map_hold.img = VK_NULL_HANDLE;
        map_hold.valid = false;
    }
    if (!map_hold.img) {
        if (!save) return;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {b->width, b->height, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &map_hold.img, &map_hold.mem, NULL) != VK_SUCCESS) {
            map_hold.img = VK_NULL_HANDLE;
            return;
        }
        map_hold.serial = b->serial, map_hold.format = b->format, map_hold.w = b->width, map_hold.h = b->height;
        vk_end_pass();
        vk_image_init_layout(vk_cmd(), map_hold.img, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (!save && !map_hold.valid) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .extent = {b->width, b->height, 1}};
    if (save) rec_CmdCopyImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, map_hold.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    else rec_CmdCopyImage(cb, map_hold.img, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_full_barrier(cb);
    map_hold.valid = true;
}
RT_ON_RESET(map_hold_reset) { map_hold.valid = false; }

// Gameplay > Mirrored world, the HUD minimap: AppMap draws the map's tiles around Link into its terrain capture (288x288,
// the 192x192 pane at 1.5x: textures.c RS_MAP), then puts that through the round mask onto the HUD. Before the first
// draw reading what was drawn into it, the capture is flipped left to right about its centre, where Link is (post
// image 42), so the minimap shows the mirrored world. Once per drawing into it: a capture kept over several frames
// isn't flipped back. True: this draw puts the flipped capture on the HUD, the minimap's icons over it are moved about
// its centre (hud_patch, HUD_MINIMAP). The pool's entry it is read through is another host object than the render
// target: matched by its storage (as shadow_copy_note).
static bool minimap_capture_is(const NvnTexture *t) {
    return t && t->target == 1 && t->width == 288 && t->height == 288 && t->format == 0x3d;
}
static bool minimap_mirror_capture(Prog *pr) {
    if (!rt_mirror()) { minimap_capture = NULL; minimap_capture_flipped = false; return false; }
    NvnTexture *rt = st.rt.ncolor > 0 ? st.rt.color[0] : NULL;
    if (minimap_capture_is(rt)) {  // (drawn into: flipped before it is read)
        minimap_capture = rt, minimap_capture_addr = rt->addr, minimap_capture_flipped = false;
        return false;
    }
    if (minimap_capture) {
        for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            if (!t || t->addr != minimap_capture_addr) continue;
            TexBackend *b = vk_tex(minimap_capture, true);
            minimap_capture = NULL;  // (tried once: a failed flip leaves it as it was)
            minimap_capture_flipped = map_mirror_image(b, 42);
            break;
        }
    }
    TexBackend *out = rt ? rt->backend : NULL;
    if (!minimap_capture_flipped || !minimap_capture_addr || !out || out->rs_group != RS_OUT) return false;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        if (t && t->addr == minimap_capture_addr) return true;
    }
    return false;
}

// Map zoom blur with Mirrored world: the blurred map (1280x720) a zoom blends back over it (the blend: a draw reading it
// and a square mask, after the map's terrain this frame, as draw_'s Map zoom blur off has it) is made from the map
// before its flip (map_background_before_cursor), so it is flipped too: in place (post image 39), once each time it is
// drawn into, at the first blend reading it after the terrain was flipped this frame. The blur's targets drawn into are
// noted by their storage: the pool's entry the blend reads one through is another host object for the same image
// (textures.c keyed_find), which is the one flipped.
static void map_blur_mirror(Prog *pr, bool map_now) {
    NvnTexture *rt = st.rt.ncolor > 0 ? st.rt.color[0] : NULL;
    if (rt && rt->target == 1 && rt->width == 1280 && rt->height == 720 && rt->addr) {
        for (int i = 0; i < 4; i++)
            if (map_blur_written[i] == rt->addr) return;
        memmove(map_blur_written + 1, map_blur_written, 3 * sizeof *map_blur_written);
        map_blur_written[0] = rt->addr;
        return;
    }
    if (!map_now || map_mirrored_frame != renderer_present_count() || pr->fi->ntex < 2) return;
    NvnTexture *t = shader_texture_object(1, &pr->fi->tex[0]), *m = shader_texture_object(1, &pr->fi->tex[1]);
    if (!t || !m || t->width != 1280 || t->height != 720 || m->width != m->height || m->width > 256 || !t->addr) return;
    for (int i = 0; i < 4; i++)
        if (map_blur_written[i] == t->addr) {
            map_blur_written[i] = 0;  // (flipped: until it is drawn into again)
            map_mirror_image(vk_tex(t, true), 39);
            return;
        }
}

// A blend into the surroundings cube (64x64, R11G11B10F) with a constant alpha: 0.2, or 1 after a load or a warp
static bool env_cube_blend(void) {
    const NvnTexture *c = st.rt.color[0];
    return st.rt.ncolor == 1 && c && c->target == 8 && c->format == 0x3f && (st.color_state[0] & 1) && st.blend[0][1] == 0x63 &&
           st.blend[0][2] == 0x64 && st.blend_color[3] > 0 && st.blend_color[3] <= 1;
}

// Is this draw a blend of the surroundings cube (64x64, R11G11B10F, constant alpha 0.2) that comes sooner than on the
// console? See cube_pace.h (#1765). The blends of 1.0 after a load or a warp, the cube filled at once, are never held.
// SAVAGEWIND_CUBE_PACE=0: every blend, as the game sends them.
static bool env_cube_held(void) {
    const NvnTexture *c = st.rt.color[0];
    if (!env_cube_blend() || !(st.blend_color[3] < 1)) return false;
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_CUBE_PACE") ? atoi(getenv("SAVAGEWIND_CUBE_PACE")) != 0 : 1;
    if (!on) return false;
    static CubePace pace;
    const NvnTextureView *v = st.rt.has_cview[0] ? &st.rt.cview[0] : NULL;
    return cube_pace_held(&pace, c->addr, v && (v->setmask & 2) ? v->min_layer : 0, v && (v->setmask & 1) ? v->base_level : 0,
                          renderer_present_count(), framepace_frame_ratio());
}

// Quick menu blur off: with the menu of weapons, shields, bows or runes open, the game shrinks the finished picture to
// 640x360 (fs b7025e455de54d02), blurs it there (9a59a0637ab21c88, a few passes) and blends it back over the window with
// the menus' plain picture draw (10e88719ecc264ca), before the menu itself. That one draw, the first after the blur, is
// skipped; the darker edges and the menu stay (discussion 1912).
// (a function of its own: draw_ keeps its shape, and with it its data in the PGO profile)
static __attribute__((noinline)) bool menu_blur_held(void) {
    static bool blurred;  // (the draw before this one wrote the blurred picture)
    const NvnTexture *c = st.rt.ncolor > 0 ? st.rt.color[0] : NULL;
    bool small = c && c->width == 640 && c->height == 360, after = blurred;
    blurred = small && (g_cur_fs_hash == UINT64_C(0xb7025e455de54d02) || g_cur_fs_hash == UINT64_C(0x9a59a0637ab21c88));
    return after && !small && !g_settings.menu_blur && g_cur_fs_hash == UINT64_C(0x10e88719ecc264ca);
}

// Is this draw one to leave out: too soon a blend of the surroundings cube, or the quick menus' blur?
static bool draw_held(void) {
    bool blur = menu_blur_held();
    return env_cube_held() || blur;
}

// The surroundings cube's thin lights, spread out (#1765). The game draws that cube a face at a time at 64x64, 1.4
// degrees a texel, and a light much thinner than a texel (the glow along a tower's sides 300 m away, a fifth of one)
// lights a whole texel where it crosses the texel's centre and none where it doesn't: a line of texels 50 times as
// bright as the sky beside them, there or not as the camera moves a metre or two, which calm water reflects from the
// cube's sharpest level as a hard bar wider than the tower. Before a face the game has drawn is mixed into the cube the
// lighting reads, a light one or two texels across and more than 4 times as bright as its surroundings (+ 0.25) gives
// way to them (shaders.c cube_thin.frag), and a part of what it had (0.05) goes back blurred over the face (a Gaussian
// of 3.5 texels), so the water shows a faint tint where the light is instead of a bar. The blur is also mixed over the
// rounds (a tenth each round, all of it after a load or a warp, which fill the cube at once): a light that is in one
// drawing of the face and not in the next fades rather than blinks. Wider lights, the sky and everything else keep
// their texels; the blurred levels are the game's own. In place, once a drawing of the face (env_faces: the next round
// mixes the same face in again). SAVAGEWIND_CUBE_THIN=<times>: how much brighter than its surroundings (4), 0: the cube
// as the game draws it. SAVAGEWIND_CUBE_HAZE=<part>[,<blur in texels>[,<mix a round>]]: 0.05,3.5,0.1 (part 0: no tint).
static struct { uint64_t addr; uint32_t drawn[6], done[6]; } env_faces[16];  // (each face's last drawing, the last done)
static uint32_t env_face_serial;
static int env_face_slot(uint64_t addr) {
    static int next;
    for (int k = 0; k < 16; k++) if (env_faces[k].addr == addr) return k;
    int k = next++ & 15;
    env_faces[k].addr = addr;
    for (int f = 0; f < 6; f++) env_faces[k].drawn[f] = ++env_face_serial, env_faces[k].done[f] = 0;  // (not known: done again)
    return k;
}
// (begin_pass) a pass that draws into a cube's first level: those faces are drawn again
static void env_cube_drawn(void) {
    const NvnTexture *c = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (!c || c->target != 8 || c->format != 0x3f || !c->addr) return;
    const NvnTextureView *v = st.rt.has_cview[0] ? &st.rt.cview[0] : NULL;
    if (v && (v->setmask & 1) && v->base_level) return;
    int k = env_face_slot(c->addr);
    for (uint32_t f = 0; f < 6; f++)
        if (!v || !(v->setmask & 2) || (f >= v->min_layer && f < v->min_layer + (v->num_layers ? v->num_layers : 1)))
            env_faces[k].drawn[f] = ++env_face_serial;
}
static TexBackend *post_image_ex(int i, uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags extra);
static VkImageView post_view(TexBackend *d);
static void post_pass_view(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, VkImageView dv, VkFormat f,
                           uint32_t w, uint32_t h, const float *pc, uint32_t pc_bytes, bool clear);
static void env_cube_thin(Prog *pr) {
    static float times = -1, haze[3] = {0.05f, 3.5f, 0.1f};  // (the part, its blur, its mix a round)
    if (times < 0) {
        times = getenv("SAVAGEWIND_CUBE_THIN") ? fmaxf(0, (float)atof(getenv("SAVAGEWIND_CUBE_THIN"))) : 4;
        const char *e = getenv("SAVAGEWIND_CUBE_HAZE");
        if (e) sscanf(e, "%f,%f,%f", &haze[0], &haze[1], &haze[2]);
        haze[0] = fmaxf(0, haze[0]), haze[1] = fminf(fmaxf(haze[1], 0.5f), 8), haze[2] = fminf(fmaxf(haze[2], 0.01f), 1);
        LOG("[vk] surroundings cube: lights over %g times their surroundings spread out, %g of them in a blur of %g texels, "
            "mixed %g a round\n", times, haze[0], haze[1], haze[2]);
    }
    const NvnTextureView *v = st.rt.has_cview[0] ? &st.rt.cview[0] : NULL;
    if (!(times > 0) || !env_cube_blend() || (v && (v->setmask & 1) && v->base_level) || !pr || !pr->fi || pr->fi->ntex < 1) return;
    const NvnTexEntry *te = shader_texture_entry(1, &pr->fi->tex[0]);  // (the cube it mixes in)
    NvnTexture *c = st.rt.color[0], *src = te ? te->tex : NULL;
    if (!src || src == c || src->target != 8 || src->format != 0x3f || src->width != c->width || src->height != c->height) return;
    TexBackend *b = vk_tex(src, true);
    uint32_t face = v && (v->setmask & 2) ? v->min_layer : 0;
    if (!b || !b->image || b->samples != 1 || b->not_attachable || b->in_feedback_layout || face >= b->layers || face >= 6) return;
    int k = env_face_slot(src->addr);
    if (env_faces[k].done[face] == env_faces[k].drawn[face]) return;  // (done since the game drew it)
    env_faces[k].done[face] = env_faces[k].drawn[face];
    vk_end_pass();
    uint32_t w = b->width, h = b->height;
    VkFormat f = b->format;
    TexBackend *t = post_image_ex(45, w, h, f, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, face, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {w, h, 1}};
    rec_CmdCopyImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    VkImageView sv[2] = {post_view(t), post_view(t)};
    if (haze[0] > 0) {  // 46: blurred left and right, 47: then up and down, mixed into 48 + the face's, the blur so far
        TexBackend *hx = post_image_ex(46, w, h, f, 0), *hn = post_image_ex(47, w, h, f, 0);
        TexBackend *ho = post_image_ex(48 + (int)face, w, h, f, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        static VkImage held[6];  // (the image each face's blur is in, while it is the same cube's)
        static uint64_t held_cube;
        if (held_cube != c->addr) { held_cube = c->addr; memset(held, 0, sizeof held); }
        float mix = st.blend_color[3] >= 1 || held[face] != ho->image ? 1 : haze[2];
        held[face] = ho->image;
        const float px[8] = {times, 0.25f, haze[1]};
        post_pass_view(cb, "cube_haze_x.frag", sv, 2, post_view(hx), f, w, h, px, sizeof px, false);
        VkImageView sy[2] = {post_view(hx), post_view(ho)};
        const float py[8] = {haze[1], mix};
        post_pass_view(cb, "cube_haze_y.frag", sy, 2, post_view(hn), f, w, h, py, sizeof py, false);
        vk_full_barrier(cb);
        VkImageCopy hc = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .extent = {w, h, 1}};
        rec_CmdCopyImage(cb, hn->image, VK_IMAGE_LAYOUT_GENERAL, ho->image, VK_IMAGE_LAYOUT_GENERAL, 1, &hc);
        sv[1] = post_view(hn);
    }
    static const VkComponentMapping id = {0};
    VkImageView dv = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, face, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    const float pc[8] = {times, 0.25f, haze[0]};  // (how much brighter than its surroundings, + how much; the part blurred)
    post_pass_view(cb, "cube_thin.frag", sv, 2, dv, f, w, h, pc, sizeof pc, false);
    vk_full_barrier(cb);
    vk_dyn_forget();
    st.rt_dirty = true;
}

static void pause_link_mirror(Prog *pr, CmdRec *r);

// Death Mountain's column of fire (one opaque draw) stands just behind the crater's rim, and seen from afar the
// depth can't tell them apart: a step is 1.6 m at 4500 m with a near plane of 0.75 m, which the game moves from
// frame to frame, so the rim's middle peak changed shape all the time (#1346, #1852). It is drawn 8 steps further
// away with that near plane, 13 m, and fewer with a nearer one, whose steps are longer; at least 3 (36 m with the
// nearest, 0.1 m), as with 2 the rim still broke now and then. Always 8 moved it by up to 100 m, another distance
// every frame, and its top, in the ash cloud, was cut off at another height each time (#1852).
// The near plane is that of the draw's own projection (the scene camera block, as in mvec.h's MvecCamera).
// rt_world_projection can already be another frame's: Link walking, it jumps between 0.1 and 1 m, and with the wrong one
// the column stood up to 130 m back for one frame and part of it blinked (#1852).
// (a function of its own: draw_ keeps its shape, and with it its data in the PGO profile)
static float volcano_steps(void) {
    enum { PROJ = 7 * 4, ROWS = 11 * 4 };
    float block[ROWS];
    const Range u = st.ubuf[0][0];
    if (!u.addr || u.size < sizeof block) return 8;
    memcpy(block, (const void *)(uintptr_t)u.addr, sizeof block);
    const float *p = block + PROJ;
    const float near_ = p[14] == -1 ? p[11] / (p[10] - 1) : 0;
    return near_ > 0 ? fmaxf(3, near_ * (8 / 0.75f)) : 8;
}

// The ground cover (Video > Ground cover: the sheets of painted grass and plants past the blades), by its three fragment
// shaders (1.9.0, by code hash): two of uking_grass's archive and one of uking_flower's. Nothing else drew with them in
// 15 places over the map.
// 8 if this draw is one of it, for rtr_capture, or 0. (Like the function below, not in draw_ itself: another branch there
// and draw_ loses its data in the PGO profile, which cost 8 to 11 % fps in Kakariko and Hateno)
static uint32_t ground_cover(Prog *pr) {
    if (!pr->cover) {
        uint64_t h = shader_code_hash((const uint8_t *)(uintptr_t)pr->code[1], pr->cmax[1], STAGE_FRAGMENT, NULL);
        pr->cover = h == 0x626a342e75aac8aeull || h == 0x86bd18e4373b52bcull || h == 0xbe1f59dc81971203ull ? 1 : -1;
    }
    return pr->cover > 0 ? 8 : 0;
}

// Mirrored world: does this draw put the world map's terrain on the screen, by whichever program? The game has another
// than the one draw_ knows (known: it is that one) while the map fades between pages.
static __attribute__((noinline)) bool map_terrain_shown(Prog *pr, const NvnTexture *rt0, bool known) {
    if (known || !rt_mirror() || pr->fi->ntex <= 0 || !rt0 || !rt0->backend || ((TexBackend *)rt0->backend)->rs_group != RS_OUT) return known;
    const NvnTexture *t = shader_texture_object(1, &pr->fi->tex[0]);
    return t && t->width == 2250 && t->height == 1080;
}

static void draw_(CmdRec *r, bool indexed) {
    if (profd) prof_tp_ = SDL_GetTicksNS();
    ProfZone pz0 = PZ_NOW();
    fg_before_draw();
    if (!st.program) { stat_skipped++; return; }
    if ((stage_cpu_opts() & 512) && shadow_budget_skip(true)) return;  // (a cascade layer left out of this frame, see there)
    static int no_key_gen = -1;
    if (no_key_gen < 0) no_key_gen = getenv("SAVAGEWIND_VK_NO_KEY_GEN") != NULL;
    uint32_t origin = nvn_window_origin(), dmode = nvn_depth_mode();
    Prog *pr;
    bool vkey_flip = origin == 0;
    bool points = r->x[0] == 0;  // (a point list: its vertex shader writes a point size, ShaderKey.point_size)
    if (!no_key_gen && dmemo.prog.pr && dmemo.prog.gen == prog_key_gen && dmemo.prog.np == st.program && dmemo.prog.origin == origin && dmemo.prog.dmode == dmode &&
        dmemo.prog.points == points) {
        pr = dmemo.prog.pr;
    } else {
        ShaderKey vkey = {0}, fkey = {0};
        vkey.glsl = fkey.glsl = 1;
        vkey.flip_y = fkey.flip_y = origin == 0;
        vkey.depth_minus_one = dmode == 0;
        vkey.point_size = points;
        for (int i = 0; i < st.nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
        for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(rt_format(i));
        pr = get_program(st.program, &vkey, &fkey);
        dmemo.prog.gen = prog_key_gen; dmemo.prog.np = st.program; dmemo.prog.origin = origin; dmemo.prog.dmode = dmode; dmemo.prog.pr = pr; dmemo.prog.points = points;
    }
    if (pr && atomic_load(&pr->state) == 0 && (one_shot_target() || draw_must_happen())) wait_built(&pr->state);
    if (!pr || atomic_load(&pr->state) != 1) {
        if (st.rt.ncolor && vk_trace_tex(st.rt.color[0]))
            vk_trace_event(st.rt.color[0], 2, NULL, 0, "draw skipped: program %s", pr ? "not compiled yet" : "missing");
        stat_skipped++;
        return;
    }
    if (stage_cpu_opts() & 64) {  // (the two shaders' info, then each stage's copy slots: see cbuf_prefetch)
        __builtin_prefetch(&pr->fi->ntex);
        __builtin_prefetch(&pr->vi->ntex);
        cbuf_prefetch(0, pr->vi);
        cbuf_prefetch(1, pr->fi);
        tex_prefetch(1, pr->fi, 0);
    }
    //if (profd) prof_program += SDL_GetTicksNS() - prof_program_start;
    {   // fragment-shader hash: skip lists (SAVAGEWIND_SKIP_FSHASH), debug logs, GPU profile labels
        static uint64_t last_fs, last_hash;
        static bool last_skip;
        static FsSel skip[16];
        static int nskip = -1, skip_gen;
        extern char g_skip_fs_live[256];
        extern volatile int g_skip_fs_gen;
        if (nskip < 0) nskip = fs_sel_parse(getenv("SAVAGEWIND_SKIP_FSHASH"), skip, 16);
        if (skip_gen != g_skip_fs_gen) {  // (developer: the control command `skipfs` replaced the list)
            skip_gen = g_skip_fs_gen;
            nskip = fs_sel_parse(g_skip_fs_live, skip, 16);
            last_fs = ~0ull;
        }
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) {
            last_fs = fs;
            // (by code address, like the program table: 512 bytes hashed byte by byte at every fragment shader change
            // cost 1% of the translation)
            static struct { uint64_t fs, hash; } memo[512];
            uint32_t ms = (uint32_t)((fs * 0x9E3779B97F4A7C15ull) >> 55);  // (code addresses are 256-aligned)
            if (fs && memo[ms].fs == fs) last_hash = memo[ms].hash;
            else {
                last_hash = fs ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200) : 0;
                memo[ms].fs = fs; memo[ms].hash = last_hash;
            }
            last_skip = false;
            for (int i = 0; i < nskip; i++) last_skip |= fs_sel_match(&skip[i], fs, last_hash);
            // (developer) SAVAGEWIND_DUMP_FS_SRC=<hash>[,<hash>...]: the translated source of those fragment shaders
            // -> build/fs_<hash>.glsl, for reading what an effect does
            static const char *dump_src = (const char *)1;
            if (dump_src == (const char *)1) dump_src = getenv("SAVAGEWIND_DUMP_FS_SRC");
            if (dump_src && pr && pr->fi && pr->fi->msl) {
                char hx[24], path[64];
                snprintf(hx, sizeof hx, "%016llx", (unsigned long long)last_hash);
                snprintf(path, sizeof path, "build/fs_%s.glsl", hx);
                FILE *f;
                if (strstr(dump_src, hx) && (f = fopen(path, "wb"))) {
                    fputs(pr->fi->msl, f);
                    fclose(f);
                    char *fx = fixed_source(pr->fi, STAGE_FRAGMENT);  // (and with this file's fixes: fs_<hash>_fixed.glsl)
                    snprintf(path, sizeof path, "build/fs_%s_fixed.glsl", hx);
                    if (fx && (f = fopen(path, "wb"))) { fputs(fx, f); fclose(f); }
                    free(fx);
                }
            }
        }
        extern volatile int g_skip_fs_off;
        if (last_skip && !g_skip_fs_off) { stat_skipped++; return; }
        if (freecam_hud_drop(pr, r)) { stat_skipped++; return; }
        if (g_debug_frame && getenv("SAVAGEWIND_LOG_FSHASH")) {
            LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
            // (with it, each texture the fragment shader reads: its size, format, storage and raw handle)
            for (int i = 0; pr && pr->fi && i < pr->fi->ntex; i++) {
                const NvnTexEntry *te = shader_texture_entry(1, &pr->fi->tex[i]);
                NvnTexture *t = te ? te->tex : NULL;
                int slot = ((int)pr->fi->tex[i].handle_offset - 0x20) / 8;
                LOG("[fshash]   t%d %ux%u fmt %d addr %llx h %llx\n", i, t ? t->width : 0u, t ? t->height : 0u,
                    t ? (int)t->format : -1, t ? (unsigned long long)t->addr : 0ull,
                    (unsigned long long)(slot >= 0 && slot < 32 ? st.tex[1][slot] : 0));
            }
        }
        g_cur_fs_hash = last_hash;
    }
    // Video > Advanced: Bloom off (0%): the bloom's draws (bloom_scale.h) clear their images instead, so the glow added over
    // the scene is black; Depth of field off: the distance blur's draw (fs f7731492223eb16a, blended over the distant
    // pixels) is skipped.
    if (g_settings.bloom == 0) {
        bool bloom = false;
        for (int i = 0; i < st.rt.ncolor; i++) {
            NvnTexture *t = st.rt.color[i];
            if (t && bloom_native_target(g_cur_fs_hash, t->target, t->format, t->width, t->height, t->samples)) {
                static const float zero[4];
                clear(i, 0, zero, 0xF, false, 0, false, 0, 0);
                bloom = true;
            }
        }
        if (bloom) { stat_skipped++; return; }
    }
    if (!g_settings.depth_of_field && g_cur_fs_hash == UINT64_C(0xf7731492223eb16a)) { stat_skipped++; return; }
    if (draw_held()) { stat_skipped++; return; }
    env_cube_thin(pr);
    // Map zoom blur off: as it opens and after each zoom, the world map blurs the screen (1280x720, four passes each
    // way) and blends that back over the map for about half a second, through a mask and a ramp. Its two blend draws
    // are skipped while the map is open (the blur passes themselves are shared with other effects): known open from the
    // screens, or from the map's terrain picture (2250x1080) put on screen earlier this frame (fs c94630386244616e), as
    // the screens don't say so on every way into the map.
    // Zooming in to the closest level, the blur is blended through that same draw instead: the screen shrunk to 320x180,
    // blurred and enlarged to 1280x720, put over the map through a dot mask (192x192) for about 100 frames.
    // The game has several programs for that blend (c94630386244616e, d1d87dfe0c81ad63 and more): any draw reading the
    // blurred 1280x720 image with a square mask after the map's picture this frame is taken as one.
    static uint64_t map_frame = UINT64_MAX, map_target_frame = UINT64_MAX;
    static NvnTexture *map_target;  // (this frame's only: map_target_frame)
    static unsigned map_fine, map_coarse, map_held;  // (this frame's places covered: by finer levels, the coarsest)
    static unsigned map_last_fine, map_last_coarse, map_same;  // (the previous map frame's, and frames unchanged since)
    static unsigned map_whole_fine;  // (the held picture's)
    NvnTexture *rt0 = st.rt.ncolor > 0 ? st.rt.color[0] : NULL;
    bool zoom_blur = g_settings.map_zoom_blur;  // (with Mirrored world: map_blur_mirror)
    if (!zoom_blur && rt0 && rt0->target == 1 && rt0->width == 2250 && rt0->height == 1080 &&
        pr->fi->ntex > 0) {  // (a tile of the map's picture: finer than the coarsest level's 135x135)
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[0]);
        if (map_target_frame != renderer_present_count()) map_fine = map_coarse = 0;
        map_target = rt0, map_target_frame = renderer_present_count();
        if (t && t->width == t->height && t->width >= 300) map_fine += t->width >= 3000 ? 4 : 1;
        else if (t && t->width == t->height && t->width >= 64) map_coarse++;
    }
    bool map_terrain = false;  // (this draw puts the terrain picture on screen: hud_mirror_patch)
    if (g_cur_fs_hash == UINT64_C(0xc94630386244616e) && pr->fi->ntex > 0) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[0]);
        if (t && t->width == 2250 && t->height == 1080) {
            map_terrain = true;
            if (map_frame + 1 != renderer_present_count() && map_frame != renderer_present_count())
                map_hold.valid = false, map_whole_fine = 0;  // (the map just opened: not last visit's picture)
            map_frame = renderer_present_count();
            if (!zoom_blur && map_target_frame == map_frame) {
                TexBackend *b = vk_tex(map_target, true);
                if (b && b->image && b->samples == 1 && b->levels >= 1 && b->layers >= 1) {
                    map_same = map_fine == map_last_fine && map_coarse == map_last_coarse ? map_same + 1 : 0;
                    map_last_fine = map_fine, map_last_coarse = map_coarse;
                    if ((map_fine && map_fine >= map_coarse) || map_same >= 2) {
                        map_hold_copy(b, true), map_held = 0;
                        map_whole_fine = map_fine;
                    } else if (map_fine * 2 < map_whole_fine && map_held < MAP_HOLD_MAX) {
                        map_hold_copy(b, false), map_held++;
                    } else map_held = 0;
                }
            }
        }
    }
    if (!zoom_blur && map_frame == renderer_present_count() && pr->fi->ntex == 2) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[0]), *m = shader_texture_object(1, &pr->fi->tex[1]);
        if (t && m && t->width == 1280 && t->height == 720 && m->width == m->height && m->width <= 256) {
            stat_skipped++;
            return;
        }
    }
    if (!zoom_blur && (g_cur_fs_hash == UINT64_C(0x6da1591e7d7e6726) ||
        g_cur_fs_hash == UINT64_C(0xdfddd20310007579)) &&
        (map_frame == renderer_present_count() || framepace_map_ui())) { stat_skipped++; return; }
    // Ambient occlusion off: clear the 400x225 HBAO target to 1.0 (unoccluded) on the final blur pass and skip
    // the AO + bilateral blur draws; the half-res composite (0f8f1af28fc2064d) then writes 1.0 into its AO channel.
    if (!g_settings.ambient_occlusion &&
        (g_cur_fs_hash == UINT64_C(0xcb54ea341e41d9c5) || g_cur_fs_hash == UINT64_C(0xb19c72f044b00219) ||
         g_cur_fs_hash == UINT64_C(0x8222f280bba07b98))) {
        if (g_cur_fs_hash == UINT64_C(0x8222f280bba07b98) && st.rt.ncolor > 0 && st.rt.color[0]) {
            static const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            clear(0, 0, one, 0xF, false, 0, false, 0, 0);
        }
        stat_skipped++;
        return;
    }
    // Lamp and torch light off: the light lamps, torches and fires cast on what is around them (the half-size local
    // light draws, fs 8223c936230681b4) is skipped; the flames and lamps themselves still glow.
    if (!g_settings.local_lights && g_cur_fs_hash == UINT64_C(0x8223c936230681b4)) { stat_skipped++; return; }
    if (g_cur_fs_hash == UINT64_C(0x8223c936230681b4) && rtr_reflections())  // (its light, for the traced reflections)
        rtr_ll_light((const float *)(uintptr_t)st.ubuf[1][1].addr, (uint32_t)st.ubuf[1][1].size);
    // Light shafts off: the beams of light through trees and openings (additive quads over the lit scene, fs
    // 30abd0464613a855) are skipped.
    if (!g_settings.light_shafts && g_cur_fs_hash == UINT64_C(0x30abd0464613a855)) { stat_skipped++; return; }
    // The bloom's fixed tap offsets must address adjacent console-size texels.
    // Enlarging those images spaces the taps apart and produces separate copies
    // of emissive details; odd mip scratch sizes also stopped inheriting scale.
    // Recognize the actual bloom shaders, not arbitrary small HDR scene targets.
    static int bloom_scaled = -1;
    if (bloom_scaled < 0) bloom_scaled = getenv("SAVAGEWIND_BLOOM_SCALED") != NULL;
    if (!bloom_scaled) {
        for (int i = 0; i < st.rt.ncolor; i++) {
            NvnTexture *t = st.rt.color[i];
            if (!t || !bloom_native_target(g_cur_fs_hash, t->target, t->format, t->width, t->height, t->samples)) continue;
            TexBackend *b = vk_tex(t, true);
            if (b->native_post) continue;
            vk_end_pass();
            if (vk_native_post_target(t)) {
                static unsigned logged;
                if (logged++ < 12) LOG("[bloom] native working target %ux%u, levels %u, fs %016llx\n",
                                      t->width, t->height, t->levels, (unsigned long long)g_cur_fs_hash);
            }
            st.rt_dirty = true;
        }
    }
    map_terrain = map_terrain_shown(pr, rt0, map_terrain);
    map_background_before_cursor();
    map_terrain_draw = map_terrain;
    if (zoom_blur && rt_mirror()) map_blur_mirror(pr, map_frame == renderer_present_count());
    minimap_terrain_draw = minimap_mirror_capture(pr);
    pause_link_mirror(pr, r);
    if (g_debug_frame) { debug_draw(pr, r, indexed); ps.dbg_draws++; }
    {   // (debugging) SAVAGEWIND_LOG_FS_CB=<fs hash>:<k>:<first float>:<count>: each frame, those floats of fragment cbuf k
        // (c[k], as the debug frame's fcb<k>) at the first draw of that shader: a parameter's course over a scripted walk
        static int on = -1;
        static uint64_t want, last_frame = ~0ull;
        static unsigned k, first, count;
        if (on < 0) {
            const char *e = getenv("SAVAGEWIND_LOG_FS_CB");
            unsigned long long h;
            on = e && sscanf(e, "%llx:%u:%u:%u", &h, &k, &first, &count) == 4 && k >= 3 && k < 21;
            want = on ? h : 0;
        }
        if (on && g_cur_fs_hash == want && renderer_present_count() != last_frame) {
            last_frame = renderer_present_count();
            Range u = st.ubuf[1][k - 3];
            char buf[1024];
            int o = snprintf(buf, sizeof buf, "[fscb] frame %llu c%u@%llx:", (unsigned long long)last_frame, k, (unsigned long long)u.addr);
            for (unsigned i = 0; i < count && u.addr && (first + i + 1) * 4 <= u.size && o < (int)sizeof buf - 16; i++)
                o += snprintf(buf + o, sizeof buf - o, " %g", ((const float *)(uintptr_t)u.addr)[first + i]);
            LOG("%s\n", buf);
        }
    }
    {   // (SAVAGEWIND_TRACE_TEX) a draw into a traced texture: its fragment shader and the textures it samples
        bool any = false;
        for (int i = 0; i < st.rt.ncolor && i < 8 && !any; i++) any = vk_trace_tex(st.rt.color[i]);
        if (any) {
            NvnTexture *srcs[16];
            int ns = 0;
            char buf[240];
            int o = 0;
            for (int sg = 0; sg < 2; sg++) {
                ShaderInfo *si = sg ? pr->fi : pr->vi;
                for (int i = 0; i < si->ntex && ns < 16; i++) {
                    NvnTexture *t = shader_texture_object(sg, &si->tex[i]);
                    srcs[ns++] = t;
                    if (t && o < (int)sizeof buf - 12) o += snprintf(buf + o, sizeof buf - o, " #%llu", (unsigned long long)t->debug_id);
                }
            }
            {   // the vertex stage's first uniform buffer (c[3]): its words 0x50..0x70 (BOTW's 2D quads: uv transform)
                Range u = st.ubuf[0][0];
                if (u.addr && u.size >= 0x70 && o < (int)sizeof buf - 60) {
                    const float *f = (const float *)(uintptr_t)(u.addr + 0x50);
                    o += snprintf(buf + o, sizeof buf - o, " | vs %llx c3@%llx %g %g %g %g / %g %g %g", (unsigned long long)
                                  st.program->stages[0].code_addr, (unsigned long long)u.addr, f[0], f[1], f[2], f[3], f[4],
                                  f[5], f[6]);
                }
            }
            buf[o] = 0;
            for (int i = 0; i < st.rt.ncolor && i < 8; i++)
                if (st.rt.color[i])
                    vk_trace_event(st.rt.color[i], g_cur_fs_hash + (uint64_t)i, srcs, ns,
                                   "draw as target %d (of %d)%s, fs %llx hash %016llx out %#x, mask %#x, samples%s", i,
                                   st.rt.ncolor, feedback_draw_writes_color(pr->fi->out_mask, st.channel_mask, i) ? "" : " NOT WRITTEN",
                                   (unsigned long long)st.program->stages[1].code_addr, (unsigned long long)g_cur_fs_hash,
                                   pr->fi->out_mask, st.channel_mask, buf);
        }
    }
    {   // (debugging) SAVAGEWIND_LOG_DRAW_INTO=<target address hex>: each draw into that texture, every frame: the layer,
        // viewport and scissor, and per sampled texture its object, image state and a hash of its game memory now
        static uint64_t into = ~0ull;
        if (into == ~0ull) { const char *e = getenv("SAVAGEWIND_LOG_DRAW_INTO"); into = e ? strtoull(e, NULL, 16) : 0; }
        if (into && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->addr == into) {
            char buf[512];
            int o = 0;
            for (int sg = 0; sg < 2; sg++) {
                ShaderInfo *si = sg ? pr->fi : pr->vi;
                for (int i = 0; i < si->ntex && o < (int)sizeof buf - 120; i++) {
                    NvnTexture *t = shader_texture_object(sg, &si->tex[i]);
                    if (!t) continue;
                    const TexBackend *b = t->backend;
                    uint64_t mh = t->addr && t->format == 0x25 && t->target == 1 && t->width <= 1024 && t->height <= 1024
                                      ? vk_hash_bytes((const void *)(uintptr_t)t->addr, (uint64_t)t->width * t->height * 4) : 0;
                    o += snprintf(buf + o, sizeof buf - o, " | %c%d #%llu %ux%u@%llx%s img %d up %d dyn %d mem %08llx data %08llx",
                                  sg ? 't' : 'v', i, (unsigned long long)t->debug_id, t->width, t->height, (unsigned long long)t->addr,
                                  t->finalized ? " FIN" : "", b != NULL, b ? b->uploaded : 0, b ? b->dynamic : 0,
                                  (unsigned long long)(mh & 0xFFFFFFFF), (unsigned long long)(b ? b->data_hash & 0xFFFFFFFF : 0));
                }
            }
            LOG("[into] frame %llu layer %u vp %.0f %.0f %.0f %.0f sc %d %d %d %d fs %llx%s\n", (unsigned long long)renderer_present_count(),
                st.rt.has_cview[0] && (st.rt.cview[0].setmask & 2) ? st.rt.cview[0].min_layer : 0, st.viewport[0][0],
                st.viewport[0][1], st.viewport[0][2], st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2],
                st.scissor[0][3], (unsigned long long)st.program->stages[1].code_addr, buf);
        }
    }
    fb_draws++;
    if (lst_on > 0) lst_draw(pr);
    uint64_t prof_stage_start = profd ? SDL_GetTicksNS() : 0;
    if (det_on()) {  // (a draw into a color target left out of the open pass: the pass ends, the next has it, det_tab)
        uint8_t det = det_current(), want = 0;
        for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (st.rt.color[i] && feedback_draw_writes_color(pr->fi->out_mask, st.channel_mask, i)) want |= (uint8_t)(1u << i);
        if (want & det) {
            det_note(det_current_key(), want);
            if (ps.open && !st.rt_dirty) st.rt_dirty = true;
            stat_det_miss++;
        }
        fbk.det_draw = det_current();
    }
    if (pr->vi->ntex > 0 || pr->vi->uses_gmem) {  // (its vertex stage reads what earlier GPU work may have written)
        if (ps.open && !st.rt_dirty && ps.frag_only) { st.rt_dirty = true; stat_frag_restarts++; }
        ps.vs_reads_next = true;  // (whichever pass begins next, also one resolve_feedback starts: a full barrier)
    }
    resolve_feedback(pr);
    fbk.det_draw = 0;
    if (profd) {
        uint64_t now = SDL_GetTicksNS();
        prof_feedback_resolve += now - prof_stage_start;
        prof_stage_start = now;
    }
    // HDR replacement shader is needed in SDR mode when: tone mapper is off (the replacement shader
    // does the bypass), or when bloom strength is scaled (not 0%, not 100%). At bloom=0% with tone
    // mapper on, the bloom targets are cleared instead and the replacement shader is not loaded.
    // A look (Video > Colour) needs it too: scene_bloom is neither 0 nor 100 then.
    bool bloom_needs_shader = scene_bloom() != 0 && scene_bloom() != 100;
    bool hdr_replacement_needed = vk_hdr_game_enabled() || !g_settings.tone_mapper || bloom_needs_shader;
    if (hdr_replacement_needed && pr->fi && pr->fi->ntex == 2 && !pr->hdr && !pr->hdr_tried)
        hdr_make_tonemap_prog(pr);
    // (ray traced reflections: the lit scene of this frame, kept for the next frame's rays to take colours from, once
    //  the draw that composites it into the final image comes)
    if (rtr_reflections() && rtr_gb[5] && rtr_gb[5]->backend && r->x[2] <= 6 && st.rt.ncolor && st.rt.color[0] &&
        vk_texture_scale_group(st.rt.color[0]) == RS_OUT) {
        static uint64_t done_frame = ~0ull;
        NvnTexture *lit = done_frame != renderer_present_count() ? scene_composite(pr, r) : NULL;
        if (lit) {  // (the image the final composite reads: the light buffer itself is reused after the scene is lit)
            done_frame = renderer_present_count();
            vk_end_pass();
            TexBackend *lb = vk_tex(lit, false);
            static int logged;
            if (!logged++) LOG("[rt] reflections: the lit scene is %ux%u format %#x (the light buffer: %ux%u %#x), fs %016llx\n", lit->width, lit->height,
                               lit->format, rtr_gb[5]->width, rtr_gb[5]->height, rtr_gb[5]->format, (unsigned long long)g_cur_fs_hash);
            rtr_scene_done(vk_cmd(), lb->image, lb->format, lb->width, lb->height);
            st.rt_dirty = true;
        }
    }
    album_before_draw(pr, r);
    scene_post(pr, r);
    if (pr->hdr && (vk_hdr_game_enabled() || !g_settings.tone_mapper || bloom_needs_shader)) pr = scene_look(pr);  // (the game's tonemap draw: HDR, tone mapper off, adjustable bloom, or a look)
    fg_draw(pr, r);
    snap_reason = "draw-depthwrite";
    if (st.rt.depth && st.ds[0] && st.ds[1]) snapshots_invalidate(st.rt.depth);
    snap_reason = "draw-colorwrite";
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && ((st.channel_mask >> (i * 4)) & 0xF)) snapshots_invalidate(st.rt.color[i]);
    if (profd) {
        uint64_t now = SDL_GetTicksNS();
        prof_snapshots += now - prof_stage_start;
        prof_stage_start = now;
    }
    {
        uint32_t sm = st.program->stage_mask, all = ~0u;  // (geometry and tessellation stages: every bound buffer)
        uint32_t cbufs[6] = {pr->vi->cbuf_mask, pr->fi->cbuf_mask, sm & 4 ? all : 0, sm & 8 ? all : 0, sm & 16 ? all : 0, 0};
        gw_check(cbufs, true, indexed ? r->x[3] : 0, indexed ? (uint64_t)r->x[2] * 4 : 0);
    }
    if (profd) {
        uint64_t now = SDL_GetTicksNS();
        prof_gw_check += now - prof_stage_start;
        prof_stage_start = now;
    }
    if (rtr_pending() && r->x[2] <= 6) {
        // the frame's structure: before the first full-screen draw that reads a shadow map (the shadow maps are drawn
        // after the G-buffer and their draws are captured too; what follows is the deferred sun shadow, which is what
        // will trace), or else before the first one into the final image
        NvnTexture *t0 = st.rt.ncolor && st.rt.color[0] ? st.rt.color[0] : st.rt.depth;
        uint8_t g0 = t0 ? vk_texture_scale_group(t0) : 0;
        bool go = g0 == RS_OUT;
        if (rtr_shadow_passes()) {
            for (int i = 0; i < pr->fi->ntex && !go && g0 != RS_SHADOW; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                go = t && vk_texture_scale_group(t) == RS_SHADOW;
            }
        } else if (t0 && rtr_depth && t0->width * 2 <= rtr_depth->width && g0 == RS_SCENE) go = true;
        if (go) rtr_scene_flush();
    }
    // (the reflections again once the late G-buffer draws are over: the first full-screen draw elsewhere after them)
    if (rtr_gb_late && rtr_reflect_waiting() && r->x[2] <= 6) {
        int nc = 0;
        for (int i = 0; i < st.rt.ncolor && i < 8; i++) nc += st.rt.color[i] != NULL;
        if (nc < 5) { rtr_gb_late = false; rtr_scene_reflect(); }
    }
    if (g_settings.volumetric_fog && rtr_comp_fs(g_cur_fs_hash)) fog_light_note();
    if (rtr_reflect_open() && rtr_comp_fs(g_cur_fs_hash)) {
        rtr_gb_late = false;
        vk_end_pass();
        rtr_reflect_done(vk_cmd());
        st.rt_dirty = true;
    }
    // (sun contact shadows, contact.c: the scene's light buffer darkened after its lighting composite)
    contact_draw(pr->vkey.flip_y, pr->vkey.depth_minus_one);
    begin_pass();
    if (ps.void_) { stat_skipped++; return; }
    if (__builtin_expect(cca.layer >= 0, 0)) cca_draw(pr->vi, pr->fi);  // (opt cascade_clear_all: a pass of the chain)
    if (rt_spike_period()) rt_spike_hook(pr, r, indexed);
    // ---- motion vectors (mvec.c): an opaque draw of a pass with the motion target is recorded (its identity and the
    // vertex shader's inputs, for the next frame); matched with one of the previous frame, it is drawn with its motion
    // program: the vertex shader also run on the previous frame's inputs, the fragment shader also writing the distance
    uint32_t mvec_seq = 0;
    bool mvec_draw = false;
    // Full-screen triangles and quads that write depth (BOTW fills the scene's depth with several: sky, far plane)
    // keep no vector: drawn after the geometry, their camera-independent positions would cover it with zeros (they get
    // the camera's motion in the fallback).
    bool fullscreen = r->x[2] <= 6 && st.viewport[0][2] >= ps.w * 0.9f / ps.sx && st.viewport[0][3] >= ps.h * 0.9f / ps.sy;
    MvecDrawIn *mdp = ps.mvec >= 0 && st.ds[0] && st.ds[1] ? mvec_draw_begin(renderer_present_count()) : NULL;
    if (mdp) {
#define md (*mdp)  // (mvec.c's place for the draw being described: only what the head counts is handed on)
        md.h.iaddr = 0, md.h.first = 0, md.h.base_vertex = 0;
        md.h.ncb = 0, md.h.ninst = 0, md.h.skey = 0;
        md.h.gen = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
        md.h.pkey = mvec_mix(st.program->stages[0].code_addr, st.program->stages[1].code_addr);
        md.h.vi = pr->vi;
        md.h.count = (uint32_t)r->x[2];
        if (indexed) {
            md.h.iaddr = r->x[3]; md.h.base_vertex = (int32_t)r->x[4]; md.h.base_inst = (uint32_t)r->x[5];
            md.h.inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        } else {
            md.h.first = (uint32_t)r->x[1]; md.h.base_inst = (uint32_t)r->x[3]; md.h.inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        }
        // the streams the vertex shader's attributes read: per-vertex ones are part of the draw's identity (their
        // addresses), instanced ones are inputs (copied by mvec.c)
        uint32_t vs_streams = 0;
        for (uint32_t m = pr->vi->attr_mask & 0xFFFF & ((1u << (st.nattrib < 16 ? st.nattrib : 16)) - 1); m; m &= m - 1)
            vs_streams |= 1u << ((st.attrib[__builtin_ctz(m)] >> 8) & 0x1F);
        for (uint32_t m = vs_streams & 0xFFFF; m; m &= m - 1) {
            int s = __builtin_ctz(m);
            if (s >= st.nstream || !st.vbuf[s].addr) continue;
            if (!st.stream[s][1]) md.h.skey = mvec_mix(md.h.skey, st.vbuf[s].addr);
            else if (md.h.ninst < MVEC_INST)
                md.in[md.h.ninst++] = (MvecInst){st.vbuf[s].addr, st.vbuf[s].size, st.stream[s][0], st.stream[s][1], (uint32_t)s, 0};
        }
        for (uint32_t m = (uint32_t)(pr->vi->cbuf_mask >> 3) & 0x3FFF; m && md.h.ncb < MVEC_CB; m &= m - 1) {  // (the game's buffers: cbuf_info's k >= 3)
            int k = 3 + __builtin_ctz(m);
            Range u = st.ubuf[0][k - 3];
            if (!u.addr) continue;
            uint64_t size = pr->vi->cbuf_size[k] ? pr->vi->cbuf_size[k] : 256;
            if ((pr->vi->cbuf_dynamic & (1u << k)) && u.size) size = u.size > 0x10000 ? 0x10000 : u.size;
            if (size > u.size && u.size) size = u.size;
            md.cb[md.h.ncb++] = (MvecCb){u.addr, (uint32_t)size, (uint8_t)k, {0}};
        }
        md.h.flags = 0;  // does the vertex shader sample a texture the GPU draws into (mvec.c w_draw: then no motion of its own)
        for (int i = 0; i < pr->vi->ntex && !md.h.flags; i++) {
            NvnTexture *et = shader_texture_object(0, &pr->vi->tex[i]);
            if (et && et->backend && ((TexBackend *)et->backend)->gpu_owned) md.h.flags = MVEC_DRAWN_TEXTURE;
        }
#undef md
        mvec_seq = mvec_draw_commit();
        // Its motion program: the vertex shader also run on the previous frame's inputs when the draw moved, which
        // mvec.c's thread tells the recorder (the push constants' mflag, rec_CmdPushConstantsMvec); a draw that stood
        // still or got no match writes zero, the camera's motion (mvec_fill), over what a draw behind it wrote.
        // Until that program is built, or when it can't be (its varyings 30 / 31 taken): the still variant, zero.
        if (!fullscreen) {
            Prog *mp = pr->mv[0][ps.mvec];
            if (mp) {
                pr = mp;
                mvec_draw = true;
            } else {
                ShaderKey mvk = {0}, mfk = {0};
                mvk.glsl = mfk.glsl = 1;
                mvk.flip_y = mfk.flip_y = origin == 0;
                mvk.depth_minus_one = dmode == 0;
                for (int i = 0; i < st.nattrib; i++) mvk.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
                for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) mfk.rt_kind[i] = (uint8_t)rt_kind(rt_format(i));  // (the bound view's, as fkey's)
                mvk.mvec = 1;
                mfk.mvec_rt = (uint8_t)(ps.mvec + 1);
                mp = get_program(st.program, &mvk, &mfk);
                if (mp && atomic_load(&mp->state) == 1) {  // (else built later)
                    pr->mv[0][ps.mvec] = mp;
                    pr = mp;
                    mvec_draw = true;
                } else {
                    mvk.mvec = 0;
                    mfk.mvec_rt = (uint8_t)(0x40 | (ps.mvec + 1));
                    mp = get_program(st.program, &mvk, &mfk);
                    if (mp && atomic_load(&mp->state) == 1) pr = mp;
                }
            }
        }
    }
    // ---- reactive mask (mvec.c): a blended effect in a pass with the motion target (not writing depth, not full-screen:
    // those are BOTW's fog and light composites) marks its pixels in the motion target's .z (its alpha, kept by MAX), for
    // a temporal upscaler to trust its history less there
    // (debugging) SAVAGEWIND_MVEC_SHOW_UNMATCHED=1: the motion passes' depth-writing draws that got no vector of their
    // own (no match in the previous frame: the camera's motion) marked as the reactive mask is, magenta in
    // SAVAGEWIND_MVEC_VIEW
    static int show_unmatched = -1;
    if (show_unmatched < 0) show_unmatched = getenv("SAVAGEWIND_MVEC_SHOW_UNMATCHED") != NULL;
    if (ps.mvec >= 0 && ((!(st.ds[0] && st.ds[1]) && (st.color_state[0] & 1)) || (show_unmatched && st.ds[0] && st.ds[1] && !mvec_draw)) && !fullscreen) {
        Prog *mp = pr->mv[1][ps.mvec];
        if (!mp) {
            ShaderKey mvk = {0}, mfk = {0};
            mvk.glsl = mfk.glsl = 1;
            mvk.flip_y = mfk.flip_y = origin == 0;
            mvk.depth_minus_one = dmode == 0;
            for (int i = 0; i < st.nattrib; i++) mvk.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
            for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) mfk.rt_kind[i] = (uint8_t)rt_kind(rt_format(i));  // (the bound view's, as fkey's)
            mfk.mvec_rt = (uint8_t)(0x80 | (ps.mvec + 1));
            mp = get_program(st.program, &mvk, &mfk);
            if (mp && atomic_load(&mp->state) != 1) mp = NULL;  // (built for the next frames)
            if (mp) pr->mv[1][ps.mvec] = mp;
        }
        if (mp) pr = mp, mvec_masked();
    }
    // ---- ray tracing capture (raytrace.c): a triangle list of the scene's G-buffer pass (or of a shadow map) is drawn
    // with its capture program, whose vertex shader also writes the positions
    if (rtr_mask_tex && ENV_ONCE("SAVAGEWIND_RT_MASK_READERS")) {  // (testing) which passes read the deferred shadow's target
        static uint64_t seen[24];
        int k = 0;
        while (k < 23 && seen[k] && seen[k] != g_cur_fs_hash) k++;
        if (!seen[k])
            for (int i = 0; i < pr->fi->ntex && i < 64; i++)
                if (shader_texture_object(1, &pr->fi->tex[i]) == rtr_mask_tex) {
                    NvnTexture *rt0 = st.rt.ncolor ? st.rt.color[0] : NULL;
                    seen[k] = g_cur_fs_hash;
                    LOG("[rt] mask reader: fs %016llx, texture %d of %d, into %ux%u (the mask's target %ux%u), %llu indices\n",
                        (unsigned long long)g_cur_fs_hash, i, pr->fi->ntex, rt0 ? rt0->width : 0, rt0 ? rt0->height : 0, rtr_mask_tex->width,
                        rtr_mask_tex->height, (unsigned long long)r->x[2]);
                }
    }
    int rt_cap_kind = 0;
    // (a draw of 6 indices or fewer under a full viewport is a full-screen one only if its vertex shader reads no
    //  camera: the flat ground and water are quads too, and left out they were holes in the structure)
    bool rt_glow = (pr->fi->out_mask & 0xF00000) != 0;  // (its fragment shader writes the light buffer, target 5: it glows)
    bool rt_has_cam = (pr->vi->cbuf_mask & 8) && st.ubuf[0][0].addr && st.ubuf[0][0].size >= 176;
    if (rtr_on() && st.rt.depth && (!fullscreen || rt_has_cam)) {
        uint8_t dg = vk_texture_scale_group(st.rt.depth);
        int ncol = 0;
        for (int i = 0; i < st.rt.ncolor && i < 8; i++) ncol += st.rt.color[i] != NULL;
        // The scene's G-buffer only. The game draws a second view of the scene every frame, half the size each way,
        // into a G-buffer of its own (open world and shrines alike). With every G-buffer taken, the last one drawn gave
        // the reflections' pass its depth and normals: where no second trace follows the late draws (the Dako Tah
        // shrine's entrance, looking down) the reflections were the small view's, a quarter of the target. The
        // structure was right either way: both views draw the same scene.
        // The scene's is the widest: a G-buffer narrower than the widest of the frame before is left out (after
        // frames without a scene, a menu, the first frame can still take the small one).
        static uint32_t gb_prev_w, gb_cur_w;
        static uint64_t gb_frame = ~0ull;
        if (dg == RS_SCENE && ncol >= 5) {
            uint64_t pf = renderer_present_count();
            if (pf != gb_frame) gb_prev_w = pf == gb_frame + 1 ? gb_cur_w : 0, gb_cur_w = 0, gb_frame = pf;
            if (st.rt.depth->width > gb_cur_w) gb_cur_w = st.rt.depth->width;
            if (st.rt.depth->width >= gb_prev_w) rt_cap_kind = 1;
            static uint32_t said_w, said_out;
            static int n_said;
            if (n_said < 24 && (rt_cap_kind ? said_w != st.rt.depth->width : said_out != st.rt.depth->width)) {
                n_said++;
                if (rt_cap_kind) said_w = st.rt.depth->width, said_out = 0;
                else said_out = st.rt.depth->width;
                LOG("[rt] a G-buffer %ux%u (viewport %gx%g) %s, frame %llu\n", st.rt.depth->width, st.rt.depth->height,
                    st.viewport[0][2], st.viewport[0][3], rt_cap_kind ? "is the scene's for ray tracing" : "is left out of ray tracing: narrower than the scene's",
                    (unsigned long long)pf);
            }
        }
        if (rt_cap_kind == 1 && rtr_reflect_waiting() && !rtr_pending()) rtr_gb_late = true;
        else if (dg == RS_SCENE && st.rt.depth == rtr_depth && st.ds[0] && st.ds[1]) rtr_left_out(6, (uint32_t)r->x[2], true, g_cur_fs_hash);
        else if (dg == RS_SHADOW && rtr_shadow_passes()) rt_cap_kind = 2;
        // what of those passes is left out, and why (counted: raytrace.c's log)
        int why = -1;
        if (!rt_cap_kind) why = -1;
        else if (r->x[0] != 4) why = 0;
        else if (!st.ds[0]) why = 1;
        else if (rt_cap_kind == 1 && (st.color_state[0] & 1)) why = 2;
        else if (rt_cap_kind != 1 && !rt_has_cam) why = 3;  // (the scene's pass: placed by the scene's camera, raytrace.c)
        else if ((uint64_t)(uint32_t)(indexed ? r->x[6] : r->x[4]) * r->x[2] > 600000) why = 4;  // (too many instances: grass)
        if (rt_cap_kind == 2 && ENV_ONCE("SAVAGEWIND_RT_SHADOW_FS")) {  // (testing) the shadow maps' fragment shaders
            static struct { uint64_t fs; uint32_t n, idx; } tab[48];
            static uint32_t tt;
            int k = 0;
            while (k < 47 && tab[k].fs && tab[k].fs != g_cur_fs_hash) k++;
            tab[k].fs = g_cur_fs_hash, tab[k].n++, tab[k].idx += (uint32_t)r->x[2];
            if (++tt % 20000 == 0)
                for (k = 0; k < 48 && tab[k].fs; k++) {
                    if (tab[k].fs == g_cur_fs_hash)
                        LOG("[rt] shadow fs %016llx (this one): discard %d, textures %d, vs cbufs %#x\n", (unsigned long long)tab[k].fs,
                            pr->fi->uses_discard, pr->fi->ntex, pr->vi->cbuf_mask);
                    LOG("[rt] shadow fs %016llx: %u draws, %u indices\n", (unsigned long long)tab[k].fs, tab[k].n, tab[k].idx);
                }
        }
        if (rt_cap_kind == 2) {  // (testing) what the shadow maps' draws are
            static uint32_t n[8], t;
            n[why + 1]++;
            if (++t % 20000 == 1) {
                LOG("[rt] shadow draws: captured %u, not a list %u, no depth test %u, blended %u, no camera block %u, instanced %u | this one: "
                    "vs cbufs %#x, slot 3 %llx size %llu, mode %llu, count %llu\n", n[0], n[1], n[2], n[3], n[4], n[5], pr->vi->cbuf_mask,
                    (unsigned long long)st.ubuf[0][0].addr, (unsigned long long)st.ubuf[0][0].size, (unsigned long long)r->x[0], (unsigned long long)r->x[2]);
                for (int k = 0; k < 14; k++) if ((pr->vi->cbuf_mask >> (3 + k)) & 1) LOG("[rt]   vs cbuf %d: size %llu, shader reads %u\n", 3 + k, (unsigned long long)st.ubuf[0][k].size, pr->vi->cbuf_size[3 + k]);
            }
        }
        if (why >= 0) {
            if (rt_cap_kind == 1) rtr_left_out(why, (uint32_t)r->x[2], st.ds[1] != 0, g_cur_fs_hash);
            rt_cap_kind = 0;
        }
        if (rt_cap_kind) {
            Prog *cp = pr->cap;
            if (!cp) {
                ShaderKey ck = pr->vkey, cf = pr->fkey;
                ck.rt_cap = 1;
                cp = get_program_(st.program, &ck, &cf);
                if (cp && atomic_load(&cp->state) == 1) pr->cap = cp;
                else cp = NULL;  // (built for the next frames)
            }
            if (cp) {
                pr = cp;
                if (rt_cap_kind == 1 && (st.depth_range[0][0] != 0.0f || st.depth_range[0][1] != 1.0f)) {
                    static int logged;
                    if (logged++ < 4) LOG("[rt] a captured draw with depth range %g..%g (fs %016llx)\n", st.depth_range[0][0], st.depth_range[0][1], (unsigned long long)g_cur_fs_hash);
                }
                if (rt_cap_kind == 1 && rtr_depth != st.rt.depth) memcpy(rtr_gb, st.rt.color, sizeof rtr_gb);
                if (rt_cap_kind == 1) rtr_depth = st.rt.depth, rtr_flip = !cp->vkey.flip_y, rtr_dm1 = cp->vkey.depth_minus_one;
            } else {
                if (rt_cap_kind == 1) rtr_left_out(5, (uint32_t)r->x[2], st.ds[1] != 0, g_cur_fs_hash);
                rt_cap_kind = 0;
            }
        }
    }
    if (st.rt.depth && !depth_read_only()) ps.ds_written = true;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++)
        if (st.rt.color[i] && feedback_draw_writes_color(pr->fi->out_mask, st.channel_mask, i)) {
            ps.color_written |= (uint8_t)(1u << i);
            fbk.det_written |= (uint8_t)(1u << i);
            ps.color_unsynced |= (uint8_t)(1u << i);
            if (!fbk.draw) pass_color_unsynced_other |= (uint8_t)(1u << i);
        }
    if (fbk.draw && ps.color_unsynced)  // (opt fb_barrier 3: what the feedback writes since the barrier were)
        fb_or_state = !fb_or_state || fb_or_state == fb_or_draw ? fb_or_draw : 2;
    if (fbt_on() && (ps.feedback || fbk.draw))
        LOG("[fbtrace] draw fs %016llx vs %010llx fb %d need %d bar %d restart %d z %d%d f%d stencil %d cmask %08x blend0 %d sc %d,%d %dx%d key %llx\n",
            (unsigned long long)g_cur_fs_hash, (unsigned long long)(st.program ? st.program->stages[0].code_addr : 0),
            fbk.draw, fbt_need & 3, !!(fbt_need & 4), !!(fbt_need & 8), st.ds[0], st.ds[1], st.ds[2], st.ds[3],
            st.channel_mask, st.blend[0][0], (int)st.scissor[0][0], (int)st.scissor[0][1], (int)st.scissor[0][2], (int)st.scissor[0][3],
            (unsigned long long)fb_or_draw);
    VkCommandBuffer cb = vk_cmd();

    uint32_t mode = (uint32_t)r->x[0];
    VkPrimitiveTopology topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) { stat_skipped++; return; }

    uint64_t prof_tk_ = profd ? SDL_GetTicksNS() : 0;
    if (profd) prof_pre += prof_tk_ - prof_tp_;
    ProfZone pz1 = PZ_NOW();
    PZ_SPAN("exec/draw/pre", pz0, pz1);
    // ---- pipeline
    Pipe *pp;
    if (!no_key_gen && dmemo.pipe[0] && dmemo.key.gen == key_gen && dmemo.key.pr == pr && dmemo.key.cls == cls && dmemo.key.fb == fbk.draw) {
        pp = dmemo.pipe[0];
        goto have_pipe;
    }
    dmemo.key.gen = key_gen; dmemo.key.pr = pr; dmemo.key.cls = cls; dmemo.key.fb = fbk.draw;
    PipeKey k;
    memset(&k, 0, sizeof k);
    k.prog = pr;
    k.s.ncolor = ps.ncolor;
    // only the pass's formats: the slots past them hold earlier passes' (not part of the pipeline, and different
    // leftovers made duplicate pipelines)
    memcpy(k.s.color, ps.color, sizeof k.s.color[0] * (ps.ncolor < 8 ? ps.ncolor : 8));
    k.s.depth = ps.depth;
    k.s.stencil = ps.stencil;
    k.s.samples = ps.samples;
    k.s.feedback = fbk.draw;
    k.s.depth_clamp = st.depth_clamp && g_vk.depth_clamp;
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        k.s.attr_mask |= 1u << i;
        uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
        uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
        if (i >= st.nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
            k.s.attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
            k.s.attr_bind[i] = ZERO_BINDING;
            k.s.used_streams |= 1u << ZERO_BINDING;
            continue;
        }
        k.s.attr_fmt[i] = vertex_format_supported(vertex_format(fmt));
        k.s.attr_off[i] = off;
        k.s.attr_bind[i] = stream;
        k.s.used_streams |= 1u << stream;
    }
    for (int s = 0; s < 16; s++) {
        if (!(k.s.used_streams & (1u << s))) continue;
        k.s.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
        k.s.divisor[s] = s < st.nstream && k.s.stride[s] ? st.stream[s][1] : 0;
        if (k.s.divisor[s] > 1 && !g_vk.divisor) k.s.divisor[s] = 1;
    }
    for (uint32_t i = 0; i < k.s.ncolor && i < 8; i++) {
        if (!st.rt.color[i] || k.s.color[i] == VK_FORMAT_UNDEFINED) continue;
        // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
        // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes (user 2026-10-08).
        k.s.write_mask[i] = ((pr->fi->out_mask >> (i * 4)) & 0xF) ? (st.channel_mask >> (i * 4)) & 0xF : 0;
        if (((st.color_state[0] >> i) & 1) && !rt_kind(rt_format(i))) {
            k.s.blend_on |= (uint8_t)(1u << i);
            memcpy(k.s.blend[i] + 1, st.blend[i] + 1, 6);  // (the factors and ops; 0 is the target index, 7 padding)
        }
    }
    // Map zoom blur off: on a zoom the map's terrain capture (2250x1080) fades the old level's tiles out and the new
    // level's in (fs 10e88719ecc264ca, alpha-blended), over the coarsest level magnified many times: the blur seen in
    // the zoom. Those tiles are drawn opaque instead (colour only; the capture's alpha is left as it is).
    if (!zoom_blur && g_cur_fs_hash == UINT64_C(0x10e88719ecc264ca) && st.rt.color[0] &&
        st.rt.color[0]->target == 1 && st.rt.color[0]->width == 2250 && st.rt.color[0]->height == 1080) {
        k.s.blend_on &= (uint8_t)~1u;
        k.s.write_mask[0] &= 0x7;
    }
    // Frame generation: a HUD draw that covers what is under it by its alpha leaves in the image's alpha how much of the
    // scene still shows, that alpha x (1 - its own) (fg_before_draw set it to 1); its colour is as the game has it
    if ((k.s.blend_on & 1) && (k.s.write_mask[0] & 7) && blend_factor(k.s.blend[0][2]) == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA &&
        fg_hud_draw()) {
        k.s.blend[0][3] = 1, k.s.blend[0][4] = k.s.blend[0][2], k.s.blend[0][6] = 1;  // (ZERO, ONE_MINUS_SRC_ALPHA, ADD)
        k.s.write_mask[0] |= 8;
    } else if (fg_hud_draw()) {
        k.s.write_mask[0] &= 7;  // (any other leaves that alpha alone)
    }
    if (ps.mvec >= 0 && (pr->fi->mvec || pr->fi->mvec_still)) k.s.write_mask[ps.mvec] = 0xF;  // (mvec.c: only motion and still programs write it)
    if (ps.mvec >= 0 && pr->fi->mvec_mask) {  // (the reactive mask: .z alone, the strongest effect kept)
        static const uint8_t max_blend[8] = {0, 2, 2, 2, 2, 5, 5, 0};  // (ONE, ONE, MAX: blend_factor, blend_op)
        k.s.write_mask[ps.mvec] = 0x4;
        k.s.blend_on |= (uint8_t)(1u << ps.mvec);
        memcpy(k.s.blend[ps.mvec], max_blend, 8);
    }
    k.s.a2c = st.ms[0xC] != 0;
    k.s.topo_class = cls;
    k.s.poly_fill = st.poly[2] != 1;
    int at = 0;  // (where it was among the last ones; a new one takes the oldest's place)
    while (at < 3 && dmemo.pipe[at] && memcmp(&dmemo.pipe[at]->k, &k, sizeof k)) at++;
    pp = dmemo.pipe[at];
    if (pp && at == 3 && memcmp(&pp->k, &k, sizeof k)) pp = NULL;
    if (!pp) {
        uint64_t ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
        if (!ph) ph = 1;
        if (!pipe_tab) pipe_tab_grow();
        uint32_t pslot = pipe_slot_of(ph, pipe_cap);
        while (pipe_tab[pslot].key && pipe_tab[pslot].key != ph) pslot = (pslot + 1) & (pipe_cap - 1);
        pp = pipe_tab[pslot].pipe;
        if (!pp) {
            if ((pipe_n + 1) * 2 > pipe_cap) {  // (an insertion: grow first, then find the slot again)
                pipe_tab_grow();
                pslot = pipe_slot_of(ph, pipe_cap);
                while (pipe_tab[pslot].key) pslot = (pslot + 1) & (pipe_cap - 1);
            }
            pp = calloc(1, sizeof *pp);
            pp->k = k;
            pipe_tab[pslot].key = ph;
            pipe_tab[pslot].pipe = pp;
            pipe_n++;
            bool must = one_shot_target() || draw_must_happen();
            WarmPipe *ready = sync_shaders() ? NULL : warm_ready(pr->vi, pr->fi, &k.s);
            if (ready) { pp->w = ready; pp->pipe = ready->pipe; atomic_store(&pp->state, 1); atomic_fetch_add(&stat_warm, 1); }
            else if (sync_shaders() || !link_now(pp, must)) run_job(build_pipeline, pp);  // (asynchronous: a link alone is done here)
        }
    }
    for (; at > 0; at--) dmemo.pipe[at] = dmemo.pipe[at - 1];
    dmemo.pipe[0] = pp;
have_pipe:
    if (atomic_load(&pp->state) == 0 && (one_shot_target() || draw_must_happen())) wait_built(&pp->state);
    if (atomic_load(&pp->state) != 1) {
        if (st.rt.ncolor && vk_trace_tex(st.rt.color[0]))
            vk_trace_event(st.rt.color[0], 3, NULL, 0, "draw skipped: pipeline %s", pp->state ? "failed" : "compiling");
        stat_skipped++;
        return;
    }
    if (no_dyn_cache) vk_dyn_forget();
    dyn_check();
    VkPipeline gp = pipe_current(pp);
    if (!DYN_SAME(pipe, gp)) rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gp);
    uint64_t prof_td_ = profd ? SDL_GetTicksNS() : 0;
    if (profd) prof_key += prof_td_ - prof_tk_;
    ProfZone pz2 = PZ_NOW();
    PZ_SPAN("exec/draw/key", pz1, pz2);

    // ---- depth / stencil (dynamic)
    static int nodt = -1;
    if (nodt < 0) nodt = getenv("SAVAGEWIND_NO_DEPTH_TEST") != NULL;
    bool dt = st.ds[0] && !nodt && ps.depth;
    if (!DYN_SAME(dt, (uint32_t)dt)) rec_CmdSetDepthTestEnable(cb, dt);
    if (!DYN_SAME(dw, (uint32_t)(dt && st.ds[1]))) rec_CmdSetDepthWriteEnable(cb, dt && st.ds[1]);
    VkCompareOp dop = dt ? compare_fn(st.ds[2]) : VK_COMPARE_OP_ALWAYS;
    // EQUAL against a depth pre-pass written by a different vertex shader (foliage, trees) needs both shaders to land
    // on identical depths. They do since the translator stopped using unpackHalf2x16 (NVIDIA ran the half math after
    // it in fp16, differently per shader: black slashes in foliage). SAVAGEWIND_VK_EQUAL_TOL=1 brings back the old
    // workaround: LESS_OR_EQUAL with a few ulps of bias towards the camera, which also let walls paint over the
    // plants stuck flat on them (beach) - so it is off.
    static int tol = -1;
    if (tol < 0) tol = getenv("SAVAGEWIND_VK_EQUAL_TOL") != NULL;
    bool equal_tol = dop == VK_COMPARE_OP_EQUAL && tol;
    if (equal_tol) dop = VK_COMPARE_OP_LESS_OR_EQUAL;
    if (!DYN_SAME(dop, (uint32_t)dop)) rec_CmdSetDepthCompareOp(cb, dop);
    bool sten = st.ds[3] && ps.stencil;
    uint32_t sops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16, scmp = st.ds[4], swm[2] = {st.stencil_mask[0], st.stencil_mask[1]};
    uint32_t sref[2] = {(uint32_t)st.stencil_ref[0], (uint32_t)st.stencil_ref[1]};
    uint32_t svm[2] = {st.stencil_vmask[0], st.stencil_vmask[1]};
    if (outlines_on() && ps.stencil && st.rt.depth && vk_texture_scale_group(st.rt.depth) == RS_SCENE) {
        for (int f = 0; f < 2; f++) swm[f] &= ~OUTLINE_BITS, svm[f] &= ~OUTLINE_BITS;  // (the game's own use of it: the other bits)
        if (dt && st.ds[1] && outline_draw(&sops, &scmp, swm, sref, sten)) sten = true;
    }
    if (!DYN_SAME(sten, (uint32_t)sten)) rec_CmdSetStencilTestEnable(cb, sten);
    if (sten) {
        for (int f = 0; f < 2; f++) {
            uint32_t o = f ? sops >> 12 : sops;
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            uint32_t *c = dc.sten_face[f];
            uint32_t fail = stencil_op(o & 0xF), pass = stencil_op((o >> 8) & 0xF), zfail = stencil_op((o >> 4) & 0xF);
            uint32_t cmp = compare_fn(f ? scmp >> 4 : scmp & 0xF);
            if (c[0] != fail || c[1] != pass || c[2] != zfail || c[3] != cmp) {
                rec_CmdSetStencilOp(cb, face, fail, pass, zfail, cmp);
                c[0] = fail; c[1] = pass; c[2] = zfail; c[3] = cmp;
            }
            if (c[4] != (svm[f] & 0xFF)) rec_CmdSetStencilCompareMask(cb, face, c[4] = svm[f] & 0xFF);
            if (c[5] != (swm[f] & 0xFF)) rec_CmdSetStencilWriteMask(cb, face, c[5] = swm[f] & 0xFF);
            if (c[6] != sref[f]) rec_CmdSetStencilReference(cb, face, c[6] = sref[f]);
        }
    }
    if (memcmp(dc.blend, st.blend_color, sizeof dc.blend)) {
        rec_CmdSetBlendConstants(cb, st.blend_color);
        memcpy(dc.blend, st.blend_color, sizeof dc.blend);
    }

    // ---- rasterizer
    uint8_t cull = st.poly[0];
    VkCullModeFlags cm = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    if (!DYN_SAME(cull, (uint32_t)cm)) rec_CmdSetCullMode(cb, cm);
    bool ccw = st.poly[1] == 1;
    static int flipw = -1;  // SAVAGEWIND_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = getenv("SAVAGEWIND_VK_FLIP_WINDING") != NULL;
    bool front_ccw = (ccw != vkey_flip) != (flipw != 0);
    VkFrontFace ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (!DYN_SAME(front, (uint32_t)ff)) rec_CmdSetFrontFace(cb, ff);
    VkPrimitiveTopology pt = native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (!DYN_SAME(topo, (uint32_t)pt)) rec_CmdSetPrimitiveTopology(cb, pt);
    bool restart = st.prim_restart && native && (mode == 3 || mode == 5);
    if (!DYN_SAME(restart, (uint32_t)restart)) rec_CmdSetPrimitiveRestartEnable(cb, restart);
    {   // nvnCommandBufferSetLineWidth, at the target's scale (BOTW's noise meter strokes its wave at 3 px, then 1.5 px)
        float lw = 1.0f;
        if (cls == 1 && g_vk.wide_lines) {
            const float *range = g_vk.props.limits.lineWidthRange;
            lw = st.line_width * ps.sy;
            lw = lw < range[0] ? range[0] : lw > range[1] ? range[1] : lw;
        }
        if (dc.line_w != lw) {  // (NaN after dyn_check: always set)
            rec_CmdSetLineWidth(cb, lw);
            dc.line_w = lw;
        }
    }
    {
        float f[3] = {0, 0, 0};
        static int off = -1;
        if (off < 0) off = getenv("SAVAGEWIND_NO_DEPTH_BIAS") != NULL;
        bool on = (st.poly[3] & 4) && !off;
        if (on) memcpy(f, st.poly_offset, sizeof f);
        if (equal_tol) { f[1] -= 8; on = true; }  // (see the EQUAL comment above: a few depth ulps nearer)
        // Death Mountain's column of fire is drawn some depth steps further away (volcano_steps).
        // SAVAGEWIND_NO_VOLCANO_FIX=1: at the game's depth.
        static int volcano = -1;
        if (volcano < 0) volcano = getenv("SAVAGEWIND_NO_VOLCANO_FIX") == NULL;
        if (volcano && !off && g_cur_fs_hash == UINT64_C(0x5445e4446c0f7ff7)) { f[1] += volcano_steps(); on = true; }
        if (!DYN_SAME(bias_on, (uint32_t)on)) rec_CmdSetDepthBiasEnable(cb, on);
        if (memcmp(dc.bias, f, sizeof f)) {
            rec_CmdSetDepthBias(cb, f[1], f[2], f[0]);
            memcpy(dc.bias, f, sizeof f);
        }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    drw.vp_sx = ps.sx; drw.vp_sy = ps.sy; drw.vp_ox = 0; drw.vp_oy = 0;
    float tint[8] = {0};  // per-draw tint (translate.c `ltint`): no game-specific highlight sets one yet
    // fragment textures are bound before deciding the viewport (drw.tex_sc / drw.tex_wh), rscale depends on the decision:
    // build the vertex set now and the fragment set after the decision (stage_set fills drw.tex_sc for stage 1).
    if (profd) prof_dyn += SDL_GetTicksNS() - prof_td_;
    PROFD_T0();
    ProfZone pz3 = PZ_NOW();
    PZ_SPAN("exec/draw/dyn", pz2, pz3);
    uint32_t dyn[64];
    int ndyn = 0;
    drw.hud_clip = drw.hud_cut = false;  // (hud_patch, while the vertex stage's constant buffers are bound)
    drw.capture_tex = g_cur_fs_hash == UINT64_C(0xc94630386244616e) && pr->fi->ntex > 0 ?
                      shader_texture_object(1, &pr->fi->tex[0]) : NULL;
    VkDescriptorSet vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, dyn, &ndyn);
    PROFD_ADD(prof_sets);
    ProfZone pz4 = PZ_NOW();
    PZ_SPAN("exec/draw/sets", pz3, pz4);
    // (not on the stack: 1.5 KB of the 4.5 KB frame, and a frame over one page is entered through ___chkstk_ms; the draw
    // path runs on one thread, and draw_ does not call itself)
    static VkDescriptorImageInfo fii[64] __attribute__((aligned(64)));
    uint64_t prof_tx_ = profd ? SDL_GetTicksNS() : 0;
    drw.sdw_fix.s = 0;
    extern uint32_t vk_view_gen;
    static int fii_nomemo = -1;
    if (fii_nomemo < 0) fii_nomemo = getenv("SAVAGEWIND_VK_NO_TEX_MEMO") != NULL;
    bool rt0_sc = st.rt.ncolor > 0 && vk_is_shadow_copy(st.rt.color[0]);
    bool fii_ok = !fii_nomemo && pr->fi->ntex > 0 && pr->fi->ntex <= 64 && !fbk.n && !scene_up.t &&
                  g_cur_fs_hash != 0xe91b1fb6e1eb920bULL && !rt0_sc;
    uint64_t fii_frame = fii_ok ? vk_frame_counter() : 0;
    uint32_t fii_tgen = (fii_ok && st.tpool) ? __atomic_load_n(&st.tpool->tex_gen, __ATOMIC_ACQUIRE) : 0;
    uint32_t fii_sgen = (fii_ok && st.spool) ? __atomic_load_n(&st.spool->sampler_gen, __ATOMIC_ACQUIRE) : 0;
    uint8_t fii_blend = st.color_state[0] & 1;
    float fii_bias = (ps.mvec >= 0 && rt_jitter_on()) ? scene_mip_bias : 0.0f;
    if (fii_ok && fii_memo.valid && fii_memo.fi == pr->fi && fii_memo.tex_gen == tex_gen[1] &&
        fii_memo.rt_gen == rt_gen && fii_memo.frame == fii_frame && fii_memo.tpool == st.tpool && fii_memo.spool == st.spool &&
        fii_memo.view_gen == vk_view_gen && fii_memo.tpool_gen == fii_tgen && fii_memo.sampler_gen == fii_sgen &&
        fii_memo.blend == fii_blend && fii_memo.bias == fii_bias) {
        drw.sdw_fix.gw = fii_memo.sdw_gw;
        drw.sdw_fix.gh = fii_memo.sdw_gh;
        drw.sdw_fix.s = fii_memo.sdw_s;
    } else {
        shadow_copy_note(pr->fi);
        if (stage_cpu_opts() & 64) tex_prefetch(1, pr->fi, 1);
        bool cacheable = fii_ok;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
            float sc[2]; uint32_t wh[2];
            texture_info(1, pr->fi, i, &fii[i], sc, wh);
            // The map's animated refraction must sample the background, before the
            // interactive cursor and its labels. Sampling the finished UI produces
            // a second, displaced scanline-shaped copy of "Mark" as the cursor moves.
            if (g_cur_fs_hash == 0xe91b1fb6e1eb920bULL && i == 1 && map_background &&
                map_background_frame == renderer_present_count()) {
                fii[i].imageView = post_view(map_background);
                fii[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                sc[0] = sc[1] = 1;
            }
            if (pr->fi->tex[i].shadow || fii[i].imageLayout == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT)
                cacheable = false;

            drw.tex_sc[1][i][0] = sc[0]; drw.tex_sc[1][i][1] = sc[1]; drw.tex_wh[1][i][0] = wh[0]; drw.tex_wh[1][i][1] = wh[1];
            if (sc[0] > 1 && wh[0] == wh[1] && !drw.sdw_fix.s) {  // a shadow map made bigger (its texel size: cbuf_info)
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                if (t && vk_texture_scale_group(t) == RS_SHADOW) { drw.sdw_fix.gw = wh[0]; drw.sdw_fix.gh = wh[1]; drw.sdw_fix.s = sc[0]; }
            }
        }
        if (cacheable) {
            fii_memo.fi = pr->fi;
            fii_memo.tex_gen = tex_gen[1];
            fii_memo.rt_gen = rt_gen;
            fii_memo.frame = fii_frame;
            fii_memo.tpool = st.tpool;
            fii_memo.spool = st.spool;
            fii_memo.view_gen = vk_view_gen;
            fii_memo.tpool_gen = fii_tgen;
            fii_memo.sampler_gen = fii_sgen;
            fii_memo.blend = fii_blend;
            fii_memo.bias = fii_bias;
            fii_memo.sdw_gw = drw.sdw_fix.gw;
            fii_memo.sdw_gh = drw.sdw_fix.gh;
            fii_memo.sdw_s = drw.sdw_fix.s;
            fii_memo.valid = true;
        } else {
            fii_memo.valid = false;
        }
    }
    drw.up_fix.sx = 0;
    {   // a scaled scene's half-size buffers brought back by nearest depth: the texel grid and step scaled (drw.up_fix)
        static int off = -1;
        if (off < 0) off = getenv("SAVAGEWIND_NO_UPSAMPLE_FIX") != NULL;
        bool scaled = !off && st.rt.ncolor && st.rt.color[0] && (ps.sx > 1 || ps.sy > 1);
        if (scaled && !pr->fs_gather) {  // (the first gathered texture's slot, from the translated source: 2 + slot)
            const char *p = pr->fi->msl ? strstr(pr->fi->msl, "textureGather(t") : NULL;
            int slot = p ? atoi(p + 15) : -1;
            pr->fs_gather = slot >= 0 && slot < pr->fi->ntex && slot < 64 ? (uint8_t)(2 + slot) : 1;
        }
        int gs = scaled ? pr->fs_gather - 2 : -1;
        NvnTexture *gt = gs >= 0 && fabsf(drw.tex_sc[1][gs][0] - ps.sx) < 0.01f * ps.sx &&
                         fabsf(drw.tex_sc[1][gs][1] - ps.sy) < 0.01f * ps.sy ? shader_texture_object(1, &pr->fi->tex[gs]) : NULL;
        TexBackend *gb = gt ? gt->backend : NULL;
        if (gb && gt->width && gt->height) {
            drw.up_fix.gw = st.rt.color[0]->width, drw.up_fix.gh = st.rt.color[0]->height;
            drw.up_fix.sx = (float)gb->width / (float)gt->width, drw.up_fix.sy = (float)gb->height / (float)gt->height;
            drw.up_fix.tw = gt->width, drw.up_fix.th = gt->height, drw.up_fix.aw = gb->width, drw.up_fix.ah = gb->height;
            ndyn = 0;  // (the vertex set again, with its constants: the first of the draw's dynamic offsets)
            vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, dyn, &ndyn);
        }
    }
    if (profd) prof_tex += SDL_GetTicksNS() - prof_tx_;
    ProfZone pz5 = PZ_NOW();
    PZ_SPAN("exec/draw/tex", pz4, pz5);
    if (fabsf(ps.sx - ps.sy) > 0.01f * ps.sy && st.rt.ncolor && renderer_texture_presented(st.rt.color[0])) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        bool reads_scene = false;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++)
            if ((drw.tex_sc[1][i][0] != 1 || drw.tex_sc[1][i][1] != 1) && drw.tex_wh[1][i][0] == st.rt.color[0]->width &&
                drw.tex_wh[1][i][1] == st.rt.color[0]->height)
                reads_scene = true;
        bool fullscreen_quad = r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height;
        bool fullscreen_fill = pr->fi->ntex == 0 && fullscreen_quad;
        if (fullscreen_quad && !reads_scene && pr->fi->ntex == 1 && (drw.tex_sc[1][0][0] != 1 || drw.tex_sc[1][0][1] != 1)) reads_scene = true;
        static uint64_t wide_frame = ~0ull;
        if (reads_scene) wide_frame = renderer_present_count();
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12) {
            const float *c = (const float *)(uintptr_t)st.ubuf[1][0].addr;
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == renderer_present_count());
        if (!composite) wide_frame = ~0ull;
        if (!composite) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(ps.sx, ps.sy);
            drw.vp_sx = drw.vp_sy = u;
            drw.vp_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            drw.vp_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
        }
    }
    // A full-screen draw into a smaller, fixed-size capture samples the reshaped final image.
    // Derive the crop from the source's guest/backing dimensions, never a window or thumbnail size.
    // Expand the viewport about its center so the target clips the original guest aspect.
    // The vertex-count guard admits simple full-screen triangles/quads; other capture meshes need
    // coverage information before opting in. Scaled blur targets and partial draws stay untouched.
    if (st.rt.ncolor == 1 && st.rt.color[0] && pr->fi->ntex == 1 && r->x[2] <= 6 &&
        vp[0] == 0 && vp[1] == 0 && vp[2] == st.rt.color[0]->width && vp[3] == st.rt.color[0]->height) {
        NvnTexture *dst = st.rt.color[0], *src = shader_texture_object(1, &pr->fi->tex[0]);
        TexBackend *d = dst->backend, *s = src ? src->backend : NULL;
        if (d && !d->scalable && ps.w == d->width && ps.h == d->height &&
            s && s->rs_group == RS_OUT && src->target == 1 && dst->target == 1 &&
            src->levels == 1 && s->samples == 1 && d->samples == 1 &&
            d->aspect == VK_IMAGE_ASPECT_COLOR_BIT && s->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
            dst->width < src->width && dst->height < src->height &&
            // A whole-pixel target can round the source aspect by up to one destination pixel.
            fabs((double)dst->width - (double)dst->height * src->width / src->height) <= 1 &&
            st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 &&
            (int64_t)st.scissor[0][0] + st.scissor[0][2] >= dst->width &&
            (int64_t)st.scissor[0][1] + st.scissor[0][3] >= dst->height) {
            float shape = (float)((double)s->width * src->height / ((double)s->height * src->width));
            float sx = drw.vp_sx * fmaxf(shape, 1), sy = drw.vp_sy / fminf(shape, 1);
            float w = dst->width * sx, h = dst->height * sy, x = (ps.w - w) * 0.5f, y = (ps.h - h) * 0.5f;
            const VkPhysicalDeviceLimits *lim = &g_vk.props.limits;
            if (isfinite(w) && isfinite(h) && w > 0 && h > 0 &&
                w <= lim->maxViewportDimensions[0] && h <= lim->maxViewportDimensions[1] &&
                x >= lim->viewportBoundsRange[0] && y >= lim->viewportBoundsRange[0] &&
                x + w <= lim->viewportBoundsRange[1] && y + h <= lim->viewportBoundsRange[1]) {
                drw.vp_sx = sx; drw.vp_sy = sy; drw.vp_ox = x; drw.vp_oy = y;
                if (ENV_ONCE("SAVAGEWIND_LOG_COPIES"))
                    LOG("[copy] fixed-aspect capture %ux%u backing %ux%u -> %ux%u: viewport %.3fx%.3f at %.3f,%.3f\n",
                        src->width, src->height, s->width, s->height, dst->width, dst->height, w, h, x, y);
            }
        }
    }
    {
        float k = 1.0f;  // (horizontal stretch of a camera-attached effect: none, the view keeps its 16:9 shape)
        float vx = vp[0] * drw.vp_sx + drw.vp_ox, vw = vp[2] * drw.vp_sx;
        set_viewport(vx, vp[1] * drw.vp_sy + drw.vp_oy, vw, vp[3] * drw.vp_sy, zn, zf);
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f | depth range %.7f %.7f\n",
                vx, vp[1] * drw.vp_sy + drw.vp_oy, vw, vp[3] * drw.vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], ps.w, ps.h,
                drw.vp_sx, drw.vp_sy, zn, zf);
        }
    }
    apply_scissor();
    float rs0[4] = {drw.vp_sx, drw.vp_sy, drw.vp_ox, drw.vp_oy};
    uint64_t prof_t1_ = profd ? SDL_GetTicksNS() : 0;
    ProfZone pz6 = PZ_NOW();
    // (Video > Game's FXAA: fxaa_patch; off under an upscaler that anti-aliases, rt_temporal_upscaler)
    drw.fxaa_off = fxaa_shader(g_cur_fs_hash) && (!g_settings.game_fxaa || rt_temporal_upscaler());
    if (drw.fxaa_off) {
        static uint64_t logged[2];
        int i = g_cur_fs_hash == logged[0] ? -1 : !logged[0] ? 0 : g_cur_fs_hash == logged[1] ? -1 : !logged[1] ? 1 : -1;
        if (i >= 0) LOG("[fxaa] the game's FXAA off (fs hash %016llx)\n", (unsigned long long)(logged[i] = g_cur_fs_hash));
    }
    int ndyn0 = ndyn;  // (the vertex set's dynamic offsets come first)
    VkDescriptorSet fset = stage_set_reuse(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, fii, dyn, &ndyn);
    drw.sdw_fix.s = 0, drw.up_fix.sx = 0, drw.fxaa_off = false;
    if (profd) prof_sets += SDL_GetTicksNS() - prof_t1_;
    PZ_SPAN("exec/draw/sets", pz6, PZ_NOW());
    VkDescriptorSet sets[2] = {vset, fset};
    if (ndyn > 32) ndyn = 32;
    if (ndyn0 > ndyn) ndyn0 = ndyn;
    if (OPT_ON(SET_BIND_ONE) && dc.layout == pr->layout && dc.ndyn == (uint32_t)ndyn && dc.ndyn0 == (uint32_t)ndyn0) {
        // (the same layout, so the set not bound again stays bound: only the stage whose set or offsets changed)
        bool s0 = dc.sets[0] != vset || memcmp(dc.dyn, dyn, (size_t)ndyn0 * 4);
        bool s1 = dc.sets[1] != fset || memcmp(dc.dyn + ndyn0, dyn + ndyn0, (size_t)(ndyn - ndyn0) * 4);
        if (s0 || s1) {
            if (s0 && s1) rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, (uint32_t)ndyn, dyn);
            else if (s0) rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 1, &sets[0], (uint32_t)ndyn0, dyn);
            else rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 1, 1, &sets[1], (uint32_t)(ndyn - ndyn0), dyn + ndyn0);
            dc.sets[0] = vset; dc.sets[1] = fset;
            memcpy(dc.dyn, dyn, (size_t)ndyn * 4);
        }
    } else if (dc.layout != pr->layout || dc.sets[0] != vset || dc.sets[1] != fset || dc.ndyn != (uint32_t)ndyn ||
        memcmp(dc.dyn, dyn, (size_t)ndyn * 4)) {
        rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, (uint32_t)ndyn, dyn);
        dc.layout = pr->layout; dc.sets[0] = vset; dc.sets[1] = fset;
        dc.ndyn = (uint32_t)ndyn; dc.ndyn0 = (uint32_t)ndyn0;
        memcpy(dc.dyn, dyn, (size_t)ndyn * 4);
    }
    if (mvec_draw) rec_CmdPushConstantsMvec(cb, pr->layout, mvec_seq);
    if (rt_cap_kind) {
        float rpc[RTR_PUSH / 4];
        // A shadow map's cutout mesh with a bone palette (vertex constant buffer 5, a kilobyte or more): a character's
        // hair or cloth. It casts whole in the rays: left to the cascades as the trees' leaves are, a character had
        // two shadows, the rays' soft one of its solid parts and the cascades' sharp one where a ray met a cutout.
        bool rt_skin_cut = rt_cap_kind == 2 && (pr->vi->cbuf_mask & 0x20) && st.ubuf[0][2].size >= 1024 && !ENV_ONCE("SAVAGEWIND_RT_NO_SKIN_CUT");
        uint64_t geo = mvec_mix(mvec_mix(indexed ? r->x[3] : 0, indexed ? (uint64_t)(uint32_t)r->x[4] : r->x[1]), r->x[2] << 8 | (uint64_t)rt_cap_kind);
        geo = mvec_mix(geo, indexed ? r->x[6] : r->x[4]);
        geo = mvec_mix(geo, st.program->stages[0].code_addr);
        for (uint32_t m = pp->k.s.used_streams & 0xFFFF; m; m &= m - 1) geo = mvec_mix(geo, st.vbuf[__builtin_ctz(m)].addr);
        rtr_first_vertices((const void *)(uintptr_t)st.vbuf[0].addr, st.vbuf[0].size);
        rtr_capture(renderer_present_count(), geo, rt_has_cam ? (const float *)(uintptr_t)st.ubuf[0][0].addr : NULL, indexed ? r->x[3] : 0, (uint32_t)r->x[1],
                    (uint32_t)r->x[2], indexed ? 0 : (uint32_t)r->x[1], indexed ? (int32_t)r->x[4] : 0,
                    (uint32_t)(indexed ? r->x[6] : r->x[4]), (uint32_t)(indexed ? r->x[5] : r->x[3]), !pr->fi->uses_discard || rt_skin_cut, (!st.poly[0] ? 0 : ((st.poly[0] == 1) == (st.poly[1] == 1)) ? 1 : 2) | (rt_glow ? 4 : 0) |
                    ground_cover(pr), rt_cap_kind, rpc);
        rec_CmdPushConstants(cb, pr->layout, VK_SHADER_STAGE_VERTEX_BIT, RTR_PUSH_OFF, RTR_PUSH, rpc);
    }
    if (pr->fi->hdr) {  // (live HDR tone-mapping settings: hdr.c vk_hdr_params)
        VkHdrParams hp;
        vk_hdr_params(&hp);
        rec_CmdPushConstants(cb, pr->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof hp, &hp);
    }

    uint64_t prof_t2_ = profd ? SDL_GetTicksNS() : 0;
    ProfZone pz7 = PZ_NOW();
    uint64_t prof_index_start = prof_t2_;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = (const void *)(uintptr_t)iaddr;
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            if (iaddr % isz == 0 && guest_fetch(iaddr, (uint64_t)count * isz, &ib.buf, &ib.off) &&
                gmem_index_hi(&ib.buf, &ib.off, (uint64_t)count * isz)) {
                if (profd) prof_index_direct++;
                race_probe_note(iaddr, (uint64_t)count * isz, true);
                scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
            } else {
                if (profd) prof_index_copy++;
                ib = vk_transient_copy(src, (uint64_t)count * isz + 4, 4);
                if (isz == 2) max_index = scan_max_u16(src, count, st.prim_restart, (uint16_t)restart, max_index);
                else max_index = scan_max_u32(src, count, st.prim_restart, restart, max_index);
            }
        } else if (native) {  // 8-bit indices: widen to 16
            if (profd) prof_index_copy++;
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
        } else {
            if (profd) prof_index_copy++;
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    uint32_t first_index = 0;
    if (use_index) {
        // (opt ib_first_index) the buffer bound at offset 0 and the draw's place in it as its first index: one bind
        // for every mesh in the heap's buffer, where its offset differed from mesh to mesh. Past 4 GB (a bigger game
        // memory) it is bound at 4 GB: RADV multiplies the first index by its size in 32 bits, so meshes with 32-bit
        // indices there read those 4 GB below theirs, and their triangles stretched across the sky (#1884)
        uint32_t isz = itype_vk == VK_INDEX_TYPE_UINT16 ? 2 : 4;
        VkDeviceSize boff = ib.off, base = ib.off & ~(VkDeviceSize)0xFFFFFFFFu;
        if (OPT_ON(IB_FIRST_INDEX) && ib.off % isz == 0 && (ib.off - base) / isz + icount <= 0x7FFFFFFFu)
            first_index = (uint32_t)((ib.off - base) / isz), boff = base;
        if (dc.ibuf != ib.buf || dc.ioff != boff || dc.itype != (uint32_t)itype_vk) {
            rec_CmdBindIndexBuffer(cb, ib.buf, boff, itype_vk);
            dc.ibuf = ib.buf; dc.ioff = boff; dc.itype = itype_vk;
        }
    }
    if (profd) {
        uint64_t now = SDL_GetTicksNS();
        prof_indices += now - prof_index_start;
        prof_index_start = now;
    }

    // ---- vertex streams: the range this draw can read, copied once per submission
    // (opt vb_one_call: the streams that change are bound after the loop, a run of consecutive ones in one call. Beta 1's
    // batched vertex binds are the same: their arrays and loop, behind this switch, so 0 still binds one at a time)
    bool vb_one = OPT_ON(VB_ONE_CALL);
    VkBuffer vbufs[17];
    VkDeviceSize voffs[17];
    uint32_t vdirty = 0;
    for (uint32_t sm = pp->k.s.used_streams & ((1u << 17) - 1); sm; sm &= sm - 1) {
        int s = __builtin_ctz(sm);
        VkSpan sp;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else {
            Range v = st.vbuf[s];
            VkBuffer dbuf;
            VkDeviceSize doff;
            if (v.addr && v.size && guest_fetch(v.addr, v.size, &dbuf, &doff) && !gmem_vertex_cut(dbuf, doff, v.size)) {
                if (profd) prof_vertex_direct++;
                race_probe_note(v.addr, v.size, false);
                if (dc.vbuf[s] != dbuf || dc.voff[s] != doff) {
                    if (vb_one) vbufs[s] = dbuf, voffs[s] = doff;
                    else rec_CmdBindVertexBuffers(cb, (uint32_t)s, 1, &dbuf, &doff);
                    dc.vbuf[s] = dbuf; dc.voff[s] = doff;
                    vdirty |= 1u << s;
                }
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy
                if (scan_isz == 2) max_index = scan_max_u16(scan_src, icount, st.prim_restart, (uint16_t)scan_restart, max_index);
                else max_index = scan_max_u32(scan_src, icount, st.prim_restart, scan_restart, max_index);
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = pp->k.s.stride[s], need;
            if (!stride) need = 256;
            else if (pp->k.s.divisor[s]) need = ((uint64_t)base_inst + inst + pp->k.s.divisor[s] - 1) / pp->k.s.divisor[s] * stride + 256;
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else {
                if (profd) prof_vertex_copy++;
                sp = guest_copy(v.addr, need ? need : 16);
            }
        }
        VkDeviceSize off = sp.off;
        if (dc.vbuf[s] != sp.buf || dc.voff[s] != off) {
            if (vb_one) vbufs[s] = sp.buf, voffs[s] = off;
            else rec_CmdBindVertexBuffers(cb, (uint32_t)s, 1, &sp.buf, &off);
            dc.vbuf[s] = sp.buf; dc.voff[s] = off;
            vdirty |= 1u << s;
        }
    }
    while (vb_one && vdirty) {
        int first = __builtin_ctz(vdirty), end = first;
        while ((vdirty >> end) & 1u) end++;
        uint32_t run = (uint32_t)(end - first);
        rec_CmdBindVertexBuffers(cb, (uint32_t)first, run, &vbufs[first], &voffs[first]);
        vdirty &= ~(((1u << run) - 1u) << first);
    }

    if (profd) prof_vertex_bind += SDL_GetTicksNS() - prof_index_start;
    if (profd) prof_vtx += SDL_GetTicksNS() - prof_t2_;
    PZ_SPAN("exec/draw/vtx", pz7, PZ_NOW());
    // ---- draw (inside an occlusion query while SAMPLES_PASSED counts)
    int oq = -1;
    if (oq_counting && oq_nrun < OQ_RUN && oq_on()) {
        uint32_t i = oq_next++ % OQ_SLOTS;
        if (oq_seq[i] != vk_pending_seq()) {  // (not reused within one submission)
            if (oq_seq[i] > vk_completed_seq()) vk_wait_seq(oq_seq[i]);
            oq_seq[i] = vk_pending_seq();
            oq_scale[i] = drw.vp_sx * drw.vp_sy > 0 ? drw.vp_sx * drw.vp_sy : 1;
            rec_CmdResetQueryPool(vk_upload_cmd(), oq_pool, i, 1);
            rec_CmdBeginQuery(cb, oq_pool, i, g_vk.occlusion_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
            oq_run[oq_nrun++] = i;
            oq = (int)i;
        }
    }
    if (use_index ? icount : count) hdr_record_draw(pr);
    if (!use_index) rec_CmdDraw(cb, count, inst, first, base_inst);
    else rec_CmdDrawIndexed(cb, icount, inst, first_index, base_vertex, base_inst);
    if (oq >= 0) rec_CmdEndQuery(cb, oq_pool, (uint32_t)oq);
    stat_draws++;
    draws_total++;
    barr.chunk_draws++;
    if (pr->vi->writes_gmem || pr->fi->writes_gmem) {
        barr.other = true;
        if (pr->vi->writes_gmem) gw_note(0);
        if (pr->fi->writes_gmem) gw_note(1);
        if (ENV_ONCE("SAVAGEWIND_LOG_HOLD")) LOG("[hold] frame %llu draw %llu: vs %llx (%d) fs %llx (%d) fs hash %016llx\n",
                                               (unsigned long long)renderer_present_count(), (unsigned long long)stat_draws,
                                               (unsigned long long)st.program->stages[0].code_addr, pr->vi->writes_gmem,
                                               (unsigned long long)st.program->stages[1].code_addr, pr->fi->writes_gmem,
                                               (unsigned long long)g_cur_fs_hash);
    }
    cum_draws++;
    if (g_debug_frame) pick_after_draw();
    if (g_gpuprof_frame && gp_n) {
        if (!gp_draws[gp_n - 1]) {  // first draw of the row: its fragment shader hash
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, ", first fs %016llx", (unsigned long long)g_cur_fs_hash);
        }
        gp_draws[gp_n - 1]++;
        gpd_stamp(cb, g_cur_fs_hash, st.program ? st.program->stages[0].code_addr : 0);
    }
    {   // (the profiler) a draw in the GPU row now open
        GpSub *g = &gp_sub[cur_sub];
        if (g->started && g->n && g->gen == prof_generation() && prof_enabled()) g->draws[g->n - 1]++;
    }
}

static void debug_save_channels(TexBackend *b, const char *path);
static void debug_save_3d(TexBackend *b, const char *path);

static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    LOG("[draw] %s inst %llu mode %llu count %llu prog vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi->cbuf_mask, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) LOG(" %ux%u/f%#x/fl%#x@%llx[%p]", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format,
                                st.rt.color[i]->flags, (unsigned long long)st.rt.color[i]->addr,
                                st.rt.color[i]->backend ? (void *)((TexBackend *)st.rt.color[i]->backend)->image : NULL);
    if (st.rt.depth) LOG(" d%#x %ux%u@%llx[%p]", st.rt.depth->format, st.rt.depth->width, st.rt.depth->height,
                         (unsigned long long)st.rt.depth->addr,
                         st.rt.depth->backend ? (void *)((TexBackend *)st.rt.depth->backend)->image : NULL);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x", st.viewport[0][0], st.viewport[0][1],
        st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0], st.ds[1], st.ds[2], st.poly[0], st.poly[1],
        st.channel_mask);
    for (int i = 0; i < st.rt.ncolor && i < 8; i++)  // blend func per enabled target: srcC dstC srcA dstA eqC eqA
        if ((st.color_state[0] >> i) & 1)
            LOG(" | bf%d %x %x %x %x %x %x", i, st.blend[i][1], st.blend[i][2], st.blend[i][3], st.blend[i][4], st.blend[i][5], st.blend[i][6]);
    LOG(" | fs out %#x | poly3 %#x offset %g %g %g | clamp %d\n", pr->fi->out_mask, st.poly[3], st.poly_offset[0], st.poly_offset[1],
        st.poly_offset[2], st.depth_clamp);
    for (int i = 0; i < 32 && i < st.nattrib; i++)  // vertex attributes: guest format, stream (stride, divisor), offset
        if (pr->vi->attr_mask & (1u << i)) {
            uint32_t a = st.attrib[i], s = (a >> 8) & 0x1F;
            LOG("[draw]   attr%d fmt %#x stream %u (stride %u div %u) off %u\n", i, a & 0xFF, s,
                s < (uint32_t)st.nstream ? st.stream[s][0] : 0, s < (uint32_t)st.nstream ? st.stream[s][1] : 0, a >> 13);
        }
    for (int i = 0; i < st.rt.ncolor; i++)  // target views (layer / level selections)
        if (st.rt.color[i] && st.rt.has_cview[i])
            LOG("[draw]   rt%d view: set %#x levels %u+%u layers %u+%u (texture target %u depth %u)\n", i, st.rt.cview[i].setmask,
                st.rt.cview[i].base_level, st.rt.cview[i].num_levels, st.rt.cview[i].min_layer, st.rt.cview[i].num_layers,
                st.rt.color[i]->target, st.rt.color[i]->depth);
    if (getenv("SAVAGEWIND_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats
        for (int s = 0; s < 2; s++) {
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)(uintptr_t)st.vbuf[s].addr;
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16; k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        if (r->x[2] <= 6 && (pr->vi->cbuf_mask & 2)) {  // vertex compiler constants (c1, after the code)
            NvnShaderStage *ss = &st.program->stages[0];
            const float *u = (const float *)(uintptr_t)(ss->code_addr + ss->const_offset);
            LOG("[draw]   vcb1:");
            for (int k = 0; k < 16 && k * 4 < (int)(ss->const_size ? ss->const_size : 16); k++) LOG(" %.9g", u[k]);
            LOG("\n");
        }
        for (int c = 0; c < 18 && r->x[2] <= 6; c++) {  // vertex cbufs of full-screen draws (k - 3: binding k)
            if (!((pr->vi->cbuf_mask >> (c + 3)) & 1) || !st.ubuf[0][c].addr) continue;
            const float *u = (const float *)(uintptr_t)st.ubuf[0][c].addr;
            LOG("[draw]   vcb%d %llx size %u:", c + 3, (unsigned long long)st.ubuf[0][c].addr, (unsigned)st.ubuf[0][c].size);
            for (int k = 0; k < 128 && k * 4 < (int)st.ubuf[0][c].size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
        for (int c = 0; c < 18; c++) {  // (binding k is ubuf k - 3)
            if (!((pr->fi->cbuf_mask >> (c + 3)) & 1) || !st.ubuf[1][c].addr) continue;
            const float *u = (const float *)(uintptr_t)st.ubuf[1][c].addr;
            LOG("[draw]   fcb%d %llx size %u:", c + 3, (unsigned long long)st.ubuf[1][c].addr, (unsigned)st.ubuf[1][c].size);
            for (int k = 0; k < 128 && k * 4 < (int)st.ubuf[1][c].size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
    }
    for (int i = 0; i < pr->vi->ntex && i < 64; i++) {  // vertex textures (displacement, vertex animation)
        NvnTexture *t = shader_texture_object(0, &pr->vi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   vtex%d: none\n", i); continue; }
        LOG("[draw]   vtex%d: %ux%u f%#x lv %u -> %ux%u addr %llx\n", i, t->width, t->height, t->format, b ? b->levels : 0,
            b ? b->width : 0, b ? b->height : 0, (unsigned long long)t->addr);
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {  // fragment textures: guest size / format, allocation, scale
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   tex%d: none\n", i); continue; }
        LOG("[draw]   tex%d: %p %ux%u f%#x lv %u -> %ux%u scale %.4f %.4f%s%s addr %llx [%p]\n", i, (void *)t, t->width, t->height,
            t->format, b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0,
            b && b->scalable ? " scalable" : "", t->finalized ? " FINALIZED" : "", (unsigned long long)t->addr,
            b ? (void *)b->image : NULL);
        LOG("[draw]   shape%d: target %u depth %u levels %u -> layers %u%s\n", i, t->target, t->depth, t->levels, b ? b->layers : 0,
            b && b->base_type == VK_IMAGE_VIEW_TYPE_2D_ARRAY ? " (array)" : "");
        {   // its sampler and swizzle (view swizzle if the pool entry overrides it)
            const NvnTexEntry *e = shader_texture_entry(1, &pr->fi->tex[i]);
            if (e && e->has_view)
                LOG("[draw]   view%d: set %#x levels %u+%u layers %u+%u format %#x target %u\n", i, e->view.setmask, e->view.base_level,
                    e->view.num_levels, e->view.min_layer, e->view.num_layers, e->view.format, e->view.target);
            int slot = ((int)pr->fi->tex[i].handle_offset - 0x20) / 8;
            uint64_t h = (slot >= 0 && slot < 32) ? st.tex[1][slot] : 0;
            uint32_t tsc = (uint32_t)(h >> 20) & 0xFFF;
            const NvnSamplerDesc *sd = h && st.spool && tsc < (uint32_t)st.spool->count ? &((NvnSamplerDesc *)st.spool->entries)[tsc] : NULL;
            const uint8_t *sw = e && e->has_view && (e->view.setmask & 8) ? e->view.swizzle : t->swizzle;
            LOG("[draw]   smp%d: type %d swz %u%u%u%u%s h %llx tsc %u", i, pr->fi->tex[i].type, sw[0], sw[1], sw[2], sw[3],
                e && e->has_view ? " (view)" : "", (unsigned long long)h, tsc);
            if (sd) LOG(" filt %u/%u wrap %u %u %u lod %g..%g bias %g aniso %g cmp %u/%u", sd->min_filter, sd->mag_filter,
                        sd->wrap[0], sd->wrap[1], sd->wrap[2], sd->lod_min, sd->lod_max, sd->lod_bias, sd->max_aniso,
                        sd->compare_mode, sd->compare_func);
            LOG("\n");
        }
    }
    {   // SAVAGEWIND_DEBUG_TEXDUMP=<fs>[,...] (see FsSel): the first such draw of a debug frame saves its fragment
        // and vertex textures (build/dtex_<hash>_<i>... / _v<i>..., see debug_save_channels; depth as .pgm) and logs
        // its vertex layout, its first vertices and its uniform buffers
        static FsSel want[8];
        static uint64_t done[8];
        static int nwant = -1;
        static int all = -1;  // SAVAGEWIND_DEBUG_TEXDUMP_ALL=1: every such draw also saves its textures whole (RGB),
                              // build/dtex_<hash>_d<draw>_<i>.png, <draw> counting the frame's draws as [pick] does
        if (nwant < 0) nwant = fs_sel_parse(getenv("SAVAGEWIND_DEBUG_TEXDUMP"), want, 8);
        if (all < 0) all = getenv("SAVAGEWIND_DEBUG_TEXDUMP_ALL") != NULL;
        for (int k = 0; k < nwant && all; k++) {
            if (!fs_sel_match(&want[k], st.program->stages[1].code_addr, g_cur_fs_hash)) continue;
            for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                TexBackend *b = t ? (TexBackend *)t->backend : NULL;
                if (!b || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) continue;
                char path[128];
                snprintf(path, sizeof path, "build/dtex_%016llx_d%u_%d.png", (unsigned long long)g_cur_fs_hash, pick.draws + 1, i);
                renderer_save_texture_tex(b, path);
                LOG("[draw]   tex%d %ux%u f%#x saved as %s\n", i, t->width, t->height, t->format, path);
            }
        }
        static long only_draw = -1;  // SAVAGEWIND_DEBUG_TEXDUMP_DRAW=<n>: that draw (numbered as [pick] does), not the first
        if (only_draw < 0) only_draw = getenv("SAVAGEWIND_DEBUG_TEXDUMP_DRAW") ? atol(getenv("SAVAGEWIND_DEBUG_TEXDUMP_DRAW")) : 0;
        static long nth = -1;  // SAVAGEWIND_DEBUG_TEXDUMP_NTH=<n>: the n-th draw of that shader in the frame (from 1)
        if (nth < 0) nth = getenv("SAVAGEWIND_DEBUG_TEXDUMP_NTH") ? atol(getenv("SAVAGEWIND_DEBUG_TEXDUMP_NTH")) : 0;
        static uint64_t seen_frame[8];
        static long seen[8];
        for (int k = 0; k < nwant; k++) {
            if (!fs_sel_match(&want[k], st.program->stages[1].code_addr, g_cur_fs_hash) || done[k] == renderer_present_count() + 1)
                continue;
            if (only_draw && pick.draws + 1 != (uint32_t)only_draw) continue;
            if (seen_frame[k] != renderer_present_count() + 1) seen_frame[k] = renderer_present_count() + 1, seen[k] = 0;
            if (nth && ++seen[k] != nth) continue;
            done[k] = renderer_present_count() + 1;
            for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                TexBackend *b = t ? (TexBackend *)t->backend : NULL;
                if (!b) continue;
                char path[128];
                snprintf(path, sizeof path, "build/dtex_%016llx_%d.%s", (unsigned long long)g_cur_fs_hash, i,
                         b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? "pgm" : "png");
                vk_end_pass();
                if (b->base_type == VK_IMAGE_VIEW_TYPE_3D) {
                    snprintf(path, sizeof path, "build/gpu3d_%llu_%ux%ux%u_f%x.raw", (unsigned long long)t->debug_id, b->width,
                             b->height, b->depth, t->format);
                    debug_save_3d(b, path);
                    continue;
                }
                if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) debug_save_depth(b, path);
                else debug_save_channels(b, path);
                LOG("[draw]   tex%d saved as %s\n", i, path);
            }
            for (int i = 0; i < pr->vi->ntex && i < 64; i++) {  // the vertex shader's textures too (vtex<i>)
                NvnTexture *t = shader_texture_object(0, &pr->vi->tex[i]);
                TexBackend *b = t ? (TexBackend *)t->backend : NULL;
                const NvnTexEntry *e = shader_texture_entry(0, &pr->vi->tex[i]);
                if (!t) { LOG("[draw]   vtex%d: none\n", i); continue; }
                LOG("[draw]   vtex%d: %ux%ux%u f%#x target %u levels %u flags %#x stride %u addr %llx%s", i, t->width, t->height, t->depth,
                    t->format, t->target, t->levels, t->flags, (unsigned)t->stride, (unsigned long long)t->addr, t->finalized ? " FINALIZED" : "");
                if (e && e->has_view)
                    LOG(" view set %#x levels %u+%u layers %u+%u format %#x", e->view.setmask, e->view.base_level, e->view.num_levels,
                        e->view.min_layer, e->view.num_layers, e->view.format);
                {
                    int slot = ((int)pr->vi->tex[i].handle_offset - 0x20) / 8;
                    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[0][slot] : 0;
                    uint32_t tsc = (uint32_t)(h >> 20) & 0xFFF;
                    const NvnSamplerDesc *sd = h && st.spool && tsc < (uint32_t)st.spool->count ? &((NvnSamplerDesc *)st.spool->entries)[tsc] : NULL;
                    LOG(" | type %d h %llx tsc %u", pr->vi->tex[i].type, (unsigned long long)h, tsc);
                    if (sd) LOG(" filt %u/%u wrap %u %u %u lod %g..%g", sd->min_filter, sd->mag_filter, sd->wrap[0], sd->wrap[1],
                                sd->wrap[2], sd->lod_min, sd->lod_max);
                }
                LOG("\n");
                if (!b) continue;
                char path[128];
                snprintf(path, sizeof path, "build/dtex_%016llx_v%d.%s", (unsigned long long)g_cur_fs_hash, i,
                         b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? "pgm" : "png");
                vk_end_pass();
                if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) debug_save_depth(b, path);
                else debug_save_channels(b, path);
            }
            LOG("[draw]   attribs:");  // the vertex layout: format / stream / offset, and each stream's first bytes
            for (int a = 0; a < 16; a++)
                if ((pr->vi->attr_mask >> a) & 1)
                    LOG(" a%d=%#x/s%u/+%u", a, a < st.nattrib ? st.attrib[a] & 0xFF : 0, a < st.nattrib ? (st.attrib[a] >> 8) & 0x1F : 99,
                        a < st.nattrib ? st.attrib[a] >> 13 : 0);
            LOG("\n");
            for (int s = 0; s < st.nstream && s < 16; s++) {
                if (!st.vbuf[s].addr) continue;
                const float *f = (const float *)(uintptr_t)st.vbuf[s].addr;
                LOG("[draw]   stream%d stride %u divisor %u %llx size %llu:", s, st.stream[s][0], st.stream[s][1],
                    (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
                for (uint64_t k = 0; k < 64 && k * 4 < st.vbuf[s].size; k++) LOG("%s%.6g", k % 8 ? " " : "\n[draw]     ", f[k]);
                LOG("\n");
            }
            if (indexed) {
                LOG("[draw]   indices (type %llu, base vertex %lld):", (unsigned long long)r->x[1], (long long)(int32_t)r->x[4]);
                for (uint64_t k = 0; k < r->x[2] && k < 64; k++)
                    LOG(" %u", r->x[1] == 0 ? ((const uint8_t *)(uintptr_t)r->x[3])[k] : r->x[1] == 1 ? ((const uint16_t *)(uintptr_t)r->x[3])[k]
                                                                                       : ((const uint32_t *)(uintptr_t)r->x[3])[k]);
                LOG("\n");
            }
            for (uint64_t k = 0; k < r->x[2] && k < 24; k++) {  // the first vertices' attributes, raw bytes in hex
                uint64_t v = indexed ? (r->x[1] == 0 ? ((const uint8_t *)(uintptr_t)r->x[3])[k] : r->x[1] == 1 ? ((const uint16_t *)(uintptr_t)r->x[3])[k]
                                                                                                 : ((const uint32_t *)(uintptr_t)r->x[3])[k]) + (int32_t)r->x[4]
                                     : r->x[1] + k;
                LOG("[draw]   vertex %llu:", (unsigned long long)v);
                for (int a = 0; a < 16 && a < st.nattrib; a++) {
                    if (!((pr->vi->attr_mask >> a) & 1)) continue;
                    uint32_t fmt = st.attrib[a] & 0xFF, s = (st.attrib[a] >> 8) & 0x1F, off = st.attrib[a] >> 13;
                    if (s >= 16 || !st.vbuf[s].addr) continue;
                    uint32_t bpb = nvn_format_info(fmt)->bpb;
                    uint64_t at = v * st.stream[s][0] + off;
                    if (at + bpb > st.vbuf[s].size) { LOG(" a%d=(out)", a); continue; }
                    const uint8_t *p = (const uint8_t *)(uintptr_t)(st.vbuf[s].addr + at);
                    LOG(" a%d=", a);
                    for (uint32_t b = 0; b < bpb && b < 16; b++) LOG("%02x", p[b]);
                }
                LOG("\n");
            }
            for (int sg = 0; sg < 2; sg++)  // and every uniform buffer either stage reads, whole (up to 4 KiB)
                for (int c = 0; c < 18; c++) {
                    ShaderInfo *si = sg ? pr->fi : pr->vi;
                    Range u = st.ubuf[sg][c];
                    if (!((si->cbuf_mask >> (c + 3)) & 1) || !u.addr) continue;
                    const float *f = (const float *)(uintptr_t)u.addr;
                    LOG("[draw]   %ccb%d %llx size %u:", sg ? 'f' : 'v', c + 3, (unsigned long long)u.addr, (unsigned)u.size);
                    for (uint32_t k = 0; k < 1024 && k * 4 < u.size; k++)
                        LOG("%s%.6g", k % 16 == 0 ? "\n[draw]     " : k % 4 ? " " : " | ", f[k]);
                    LOG("\n");
                }
            for (int sg = 0; sg < 2; sg++) {  // the compiler constants (c1) of either stage, exact
                const NvnShaderStage *ss = &st.program->stages[sg];
                if (!ss->code_addr || !ss->const_size) continue;
                const uint32_t *u = (const uint32_t *)(uintptr_t)(ss->code_addr + ss->const_offset);
                LOG("[draw]   %ccb1 size %u:", sg ? 'f' : 'v', ss->const_size);
                for (uint32_t k = 0; k < 256 && k * 4 < ss->const_size; k++) LOG(" %08x", u[k]);
                LOG("\n");
            }
        }
    }
}

// ================================================================== present helpers (device.c)
static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

// kind: PRESENT_CVD the Colour vision variant (present_cvd.frag: the matrix as fragment push constants at 32..80)
enum { PRESENT_PLAIN, PRESENT_CVD };
static VkPipeline present_pipeline_kind(VkFormat fmt, int kind) {
    static struct { VkFormat f; int kind; VkPipeline p; } cache[12];
    for (int i = 0; i < 12; i++) if (cache[i].p && cache[i].f == fmt && cache[i].kind == kind) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        VkPushConstantRange r[2] = {{VK_SHADER_STAGE_VERTEX_BIT, 0, 32}, {VK_SHADER_STAGE_FRAGMENT_BIT, 32, 48}};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 2, .pPushConstantRanges = r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(kind == PRESENT_CVD ? "present_cvd.frag" : "present.frag"), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    VkPipeline p;
    VK_CHECK(vk_create_graphics_pipelines(g_vk.pcache, 1, &pi, &p));
    for (int i = 0; i < 12; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].kind = kind; cache[i].p = p; break; }
    return p;
}
static VkPipeline present_pipeline(VkFormat fmt) { return present_pipeline_kind(fmt, PRESENT_PLAIN); }

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
static VkImageView raw_view(TexBackend *b) {
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX. Each pass: a fullscreen triangle into an RGBA8 image (gamma-encoded, like the input);
// up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;

static VkPipeline post_pipeline(const char *fs, VkFormat fmt) {
    static struct { const char *fs; VkFormat f; VkPipeline p; } cache[64];
    for (int i = 0; i < 64; i++) if (cache[i].p && cache[i].fs == fs && cache[i].f == fmt) return cache[i].p;
    if (!post_layout) {
        VkDescriptorSetLayoutBinding b[3];
        for (uint32_t i = 0; i < 3; i++)
            b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128};  // (32 bytes, or up to 128: post_pass_pc; fg_mv.frag 128)
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
    }
    char with_look[16] = "";  // (the fog under a look: its vertex shader works out what the look makes of the greys)
    if (!strncmp(fs, "volfog.frag.", 12)) snprintf(with_look, sizeof with_look, "volfog.vert.%d", atoi(fs + 12));
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader(*with_look ? with_look : "post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    VkPipeline p;
    VK_CHECK(vk_create_graphics_pipelines(g_vk.pcache, 1, &pi, &p));
    for (int i = 0; i < 64; i++) if (!cache[i].p) { cache[i].fs = fs; cache[i].f = fmt; cache[i].p = p; break; }
    return p;
}

// Post image `i` at w x h in format f (kept until the size or format changes). 0, 1: SMAA edges / weights, 2: SMAA
// output, 3, 4: FSR EASU / RCAS of the presented image; 5, 6: FSR EASU / RCAS of the 3D scene (5 also the scene
// brought down to the window's size, Render scale over 100%), 7: its CAS
// sharpening (scene_post), 32: its colour grading, 33: the map background before cursor UI, 34: its DLSS output,
// 35: DLSS's motion vectors (dlss_scene); Mirrored world's flipped copies: 38 the scene's (scene_post),
// 42 the minimap's (map_mirror_image), 39 / 40 the map zoom blur's and frame generation's (map_blur_mirror,
// vk_fg_generate), 43 / 44 the pause menu without and with Link (pause_link_mirror), 45 a face of the surroundings cube
// (env_cube_thin; 46 / 47 its blur, 48-53 each face's blur so far), 54: debanding, 55: volumetric fog (both scene_post),
// 56-59 the screen filter: its blocks and its picture, for the window (56, 57) and for the 3D image alone (58, 59), 60: outlines.
enum { POST_IMAGES = 63 };  // (mvec: 8 the object vectors, 9 the debug view, 10 the motion vectors, 11 / 12 TAA's
                            //  history; FSR 3: 13 its output, 14 the depth, 15 the reactive mask; 16-31 TAA: mvec_taa; 36-37 GTAO;
                            //  61: vignette, 62: film grain)
static TexBackend *post_image_ex(int i, uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags extra);
static TexBackend *post_image(int i, uint32_t w, uint32_t h, VkFormat f) { return post_image_ex(i, w, h, f, 0); }
// Gameplay > Mirrored world: whether a mirrored blit can read and write image `b` (one sample, colour, a format the
// GPU blits from and to)
static bool mirror_blit_ok(const TexBackend *b) {
    if (!b || !b->image || b->samples != 1 || b->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return false;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, b->format, &fp);
    VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    return (fp.optimalTilingFeatures & blit) == blit;
}
// ... and that blit: all of `src` onto all of `dst`, left and right swapped (both in the general layout, outside a pass)
static void mirror_blit(VkCommandBuffer cb, const TexBackend *src, const TexBackend *dst) {
    vk_full_barrier(cb);
    int32_t sw = (int32_t)src->width, sh = (int32_t)src->height, dw = (int32_t)dst->width, dh = (int32_t)dst->height;
    VkImageBlit flip = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .srcOffsets = {{sw, 0, 0}, {0, sh, 1}},  // (x reversed: the blit mirrors)
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstOffsets = {{0, 0, 0}, {dw, dh, 1}}
    };
    rec_CmdBlitImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &flip, VK_FILTER_NEAREST);
    vk_full_barrier(cb);
}
// Image `b` flipped left to right in place, through post image `slot` (the mirrored blit there, copied back): about
// its centre, where the map's 16:9 layout is centred at every window shape (the minimap's capture: where Link is).
// False: left as it was.
static bool map_mirror_image(TexBackend *b, int slot) {
    if (!mirror_blit_ok(b)) return false;
    vk_end_pass();
    TexBackend *m = post_image_ex(slot, b->width, b->height, b->format, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!m) return false;
    VkCommandBuffer cb = vk_cmd();
    mirror_blit(cb, b, m);
    VkImageCopy back = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .extent = {b->width, b->height, 1}};
    rec_CmdCopyImage(cb, m->image, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &back);
    vk_full_barrier(cb);
    vk_dyn_forget();
    return true;
}

// Gameplay > Mirrored world, the pause menu: Link's model there is a scene of its own (G-buffer, light, bloom) over a copy
// of the menu's background, put back into the final image by one full-screen draw (with the scene's depth bound) before
// any of the menu's panes. The background is the world's last picture, flipped already, and the panes aren't flipped, so
// only he is: the image is kept before that draw, and at the next one he is drawn again over it, flipped about the
// image's middle (pause_link.frag): the game was made to draw him as far to the other side (rt_persp_offset), so he lands
// in his own place on every window, with nothing of what he holds missing. That draw is told by both images' format (the
// scene's own full-screen passes use others). Not a scene_composite: its source is not at the scene's resolution.
static void pause_link_copy(VkCommandBuffer cb, const TexBackend *from, const TexBackend *to) {
    VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .extent = {from->width, from->height, 1}};
    vk_full_barrier(cb);
    rec_CmdCopyImage(cb, from->image, VK_IMAGE_LAYOUT_GENERAL, to->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_full_barrier(cb);
}
static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear);
static void pause_link_mirror(Prog *pr, CmdRec *r) {
    static uint64_t frame = UINT64_MAX;  // (the frame the background was kept in, the model's draw just made)
    static TexBackend *image, *depth;
    if (frame != UINT64_MAX) {
        bool now = frame == renderer_present_count();
        frame = UINT64_MAX;
        TexBackend *bg = now ? post_image_ex(43, image->width, image->height, image->format, VK_IMAGE_USAGE_TRANSFER_DST_BIT) : NULL;
        TexBackend *all = bg ? post_image_ex(44, image->width, image->height, image->format, VK_IMAGE_USAGE_TRANSFER_DST_BIT) : NULL;
        if (all) {
            vk_end_pass();
            VkCommandBuffer cb = vk_cmd();
            pause_link_copy(cb, image, all);
            static const VkComponentMapping id = {0};
            VkImageView src[3] = {post_view(all), post_view(bg),
                                  vk_image_view(depth, VK_IMAGE_VIEW_TYPE_2D, depth->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT)};
            const float pc[8] = {0, 0, 0, 0, (float)image->width, (float)image->height, 0, 0};
            post_pass(cb, "pause_link.frag", src, 3, image, pc, false);
            vk_full_barrier(cb);
            vk_dyn_forget();
            st.rt_dirty = true;
        }
    }
    if (!rt_mirror() || !rt_pause_link_flipped() || r->x[2] > 6 || st.rt.ncolor != 1 || !st.rt.depth) return;
    NvnTexture *rt = st.rt.color[0];
    if (!rt || rt->target != 1 || rt->width != 1920 || rt->height != 1080 || rt->format != 0x3d || vk_texture_scale_group(rt) != RS_OUT ||
        st.viewport[0][2] < 1920 || pr->fi->ntex != 1) return;
    NvnTexture *t = shader_texture_object(1, &pr->fi->tex[0]);
    if (!t || t == rt || t->addr == rt->addr || t->width != 1920 || t->height != 1080 || t->format != 0x3d) return;
    TexBackend *b = vk_tex(rt, true), *d = vk_tex(st.rt.depth, true);
    if (!b || !b->image || b->samples != 1 || !d || !d->image || d->samples != 1 || !(d->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
    vk_end_pass();
    TexBackend *bg = post_image_ex(43, b->width, b->height, b->format, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!bg) return;
    pause_link_copy(vk_cmd(), b, bg);
    st.rt_dirty = true;
    image = b, depth = d, frame = renderer_present_count();
}

// Keep the map's decorative refraction separate from its interactive UI.
// The 830x160 caption capture precedes the cursor's arrows and text. At that
// point the main target still contains only the map and its world markers.
// Gameplay > Mirrored world: the terrain's own quad is drawn flipped (hud_mirror_patch),
// so the capture already has the flipped map.
static void map_background_before_cursor(void) {
    uint64_t frame = renderer_present_count();
    if (!g_site.pause_state || LD32(g_site.pause_state) != 2) {
        map_background_target = NULL; map_background_main_frame = map_background_frame = UINT64_MAX;
        return;
    }
    NvnTexture *rt = st.rt.ncolor == 1 ? st.rt.color[0] : NULL;
    if (!rt) return;
    if (rt->width == 1920 && rt->height == 1080 && rt->backend) {
        map_background_target = rt; map_background_main_frame = frame; return;
    }
    if (rt->width != 830 || rt->height != 160 || !map_background_target ||
        map_background_main_frame != frame || map_background_frame == frame) return;
    TexBackend *src = map_background_target->backend;
    if (!src || src->samples != 1 || src->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return;
    vk_end_pass();
    map_background = post_image_ex(33, 1920, 912, src->format, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!map_background) return;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    float shape = output_view_shape();
    float edge = (56.0f / 720) * (output_tall_map(shape) ? shape : 1);
    VkImageBlit region = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .srcOffsets = {{0, (int32_t)(src->height * edge), 0},
                       {(int32_t)src->width, (int32_t)(src->height * (1 - edge)), 1}},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstOffsets = {{0, 0, 0}, {1920, 912, 1}}
    };
    rec_CmdBlitImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, map_background->image,
                     VK_IMAGE_LAYOUT_GENERAL, 1, &region, VK_FILTER_LINEAR);
    vk_full_barrier(cb);
    vk_dyn_forget();
    map_background_frame = frame;
}

// (extra: usages besides sampling, rendering and copying from, e.g. storage for TAA's passes and FSR 3's output)
static TexBackend *post_image_ex(int i, uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags extra) {
    static TexBackend img[POST_IMAGES];
    static VkImageUsageFlags usage[POST_IMAGES];
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h || d->format != f || usage[i] != extra)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        vk_collect_dead();  // (images released earlier: room for this one on a card short of VRAM)
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = f, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | extra};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkResult r = vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL);
        if (r != VK_SUCCESS) {
            vk_collect_dead();
            r = vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL);
            if (r != VK_SUCCESS) {  // (still no room in VRAM: in system memory, slower but no abort)
                ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
                VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
            }
        }
        usage[i] = extra;
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        rec_CmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return post_view(d);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
// (into view `dv`, w x h in format f: post_pass_pc's, for a view other than the image's first layer and level)
static void post_pass_view(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, VkImageView dv, VkFormat f,
                           uint32_t w, uint32_t h, const float *pc, uint32_t pc_bytes, bool clear) {
    VkPipeline pipe = post_pipeline(fs, f);  // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    vk_full_barrier(cb);
    gp_mark(cb, "post %s %ux%u", fs, w, h);
    ck_mark(cb, fs, w, h, 0, 0, 0, 0);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dv,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet wr[3];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                       .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                       .pImageInfo = &ii[i]};
    }
    rec_UpdateDescriptorSets((uint32_t)n, wr);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vk_dyn_forget();
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    rec_CmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, pc_bytes, pc);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
}
static void post_pass_pc(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float *pc,
                         uint32_t pc_bytes, bool clear) {
    post_pass_view(cb, fs, srcs, n, post_view(dst), dst->format, dst->width, dst->height, pc, pc_bytes, clear);
}

static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear) {
    post_pass_pc(cb, fs, srcs, n, dst, pc, 32, clear);
}

// One compute post pass (TAA's, shaders.c taa_*.comp): srcs sampled at bindings 0..n-1 (linear / clamp), dsts as
// storage images at 8..8+m-1 (post images made with VK_IMAGE_USAGE_STORAGE_BIT), 8x8 groups over w x h, 64 bytes of
// push constants.
static VkPipelineLayout cpost_layout;
static VkDescriptorSetLayout cpost_set_layout;
static void cpost_pass(VkCommandBuffer cb, const char *cs, const VkImageView *srcs, int n, TexBackend *const *dsts, int m,
                       const float pc[16], uint32_t w, uint32_t h) {
    static struct { const char *cs; VkPipeline p; } cache[16];
    VkPipeline pipe = VK_NULL_HANDLE;
    for (int i = 0; i < 16 && !pipe; i++) if (cache[i].p && cache[i].cs == cs) pipe = cache[i].p;
    if (!pipe) {
        if (!cpost_layout) {
            VkDescriptorSetLayoutBinding b[16];
            for (uint32_t i = 0; i < 16; i++)
                b[i] = (VkDescriptorSetLayoutBinding){i, i < 8 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                                      1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
            VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 16,
                                                  .pBindings = b};
            VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &cpost_set_layout));
            VkPushConstantRange r = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 64};
            VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                             .pSetLayouts = &cpost_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
            VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &cpost_layout));
        }
        VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                    .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = vk_builtin_shader(cs), .pName = "main"},
                                          .layout = cpost_layout};
        VK_CHECK(vk_create_compute_pipelines(g_vk.pcache, 1, &ci, &pipe));
        for (int i = 0; i < 16; i++) if (!cache[i].p) { cache[i].cs = cs; cache[i].p = pipe; break; }
    }
    vk_full_barrier(cb);
    gp_mark(cb, "post %s %ux%u", cs, w, h);
    ck_mark(cb, cs, w, h, 0, 0, 0, 0);
    VkDescriptorSet ds = vk_alloc_set(cpost_set_layout);
    VkDescriptorImageInfo ii[16];
    VkWriteDescriptorSet wr[16];
    int k = 0;
    for (int i = 0; i < n; i++, k++) {
        ii[k] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        wr[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                       .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                       .pImageInfo = &ii[k]};
    }
    for (int i = 0; i < m; i++, k++) {
        ii[k] = (VkDescriptorImageInfo){VK_NULL_HANDLE, post_view(dsts[i]), VK_IMAGE_LAYOUT_GENERAL};
        wr[k] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 8 + (uint32_t)i,
                                       .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &ii[k]};
    }
    rec_UpdateDescriptorSets((uint32_t)k, wr);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cpost_layout, 0, 1, &ds, 0, NULL);
    rec_CmdPushConstants(cb, cpost_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, pc);
    rec_CmdDispatch(cb, (w + 7) / 8, (h + 7) / 8, 1);
}

// ---- Video > Colour > Screen filter (screen_filter.h): the picture as another kind of screen would show it. Over the
// whole picture at its size in the window (vk_present_draw), or over the 3D image alone, last in scene_post, so the HUD
// drawn afterwards stays as it is. The 3D glasses always there: they need the scene's depth, and the HUD stays flat.
static int filter_in_scene(void) {
    int f = g_settings.screen_filter;
    return f <= FILTER_OFF || f >= FILTER_COUNT || !g_settings.screen_filter_strength ? FILTER_OFF
         : f == FILTER_GLASSES || !filter_takes_hud(f, g_settings.screen_filter_hud) ? f : FILTER_OFF;
}
static int filter_in_window(void) {
    int f = g_settings.screen_filter;
    return f <= FILTER_OFF || f >= FILTER_COUNT || !g_settings.screen_filter_strength || filter_in_scene() ? FILTER_OFF : f;
}
// The scene's depth for the 3D glasses: its image, how to tell metres from it and if the picture was flipped since.
typedef struct { VkImageView view; float inv_proj[16]; bool mirrored; } FilterDepth;

// src (its part `crop`; NULL: all) through filter f into a w x h image of format `fmt`. bottom_up: src's rows; out_up:
// the result's. lin: linear light, else sRGB-encoded values.
static TexBackend *screen_filter(VkCommandBuffer cb, int f, VkImageView src, const float *crop, bool bottom_up, bool out_up,
                                 bool lin, uint32_t w, uint32_t h, VkFormat fmt, const FilterDepth *depth, int slot) {
    int cell = (int)lroundf((float)g_settings.screen_filter_size * (float)h / 1080.0f);
    if (cell < 2) cell = 2;
    float pc[24] = {(float)w, (float)h, (float)f, g_settings.screen_filter_strength / 100.0f, 0, 0, 1, 1};
    if (crop) memcpy(pc + 4, crop, 16);
    pc[8] = filter_is_tv(f) ? g_settings.screen_filter_curve / 50.0f : 0;
    pc[9] = (float)cell;
    pc[10] = (float)(SDL_GetTicks() % 600000) / 1000.0f;
    pc[11] = lin;
    pc[12] = out_up;
    pc[13] = bottom_up;
    if (depth) {
        const float *m = depth->inv_proj;  // (a point's distance only needs its depth: z = (x d + z) / (y d + w))
        pc[14] = depth->mirrored;
        pc[15] = nvn_depth_mode() == 0;
        pc[16] = m[10], pc[17] = m[11], pc[18] = m[14], pc[19] = m[15];
        pc[20] = 0.006f * pc[3];  // (each eye's largest shift, of the picture's width)
        pc[21] = 5.0f;            // (metres: about where the camera has Link)
    }
    VkImageView in[3] = {src, src, depth ? depth->view : src};
    if (filter_is_blocks(f)) {
        TexBackend *c = post_image(slot, (w + cell - 1) / cell, (h + cell - 1) / cell, VK_FORMAT_R16G16B16A16_SFLOAT);
        post_pass_pc(cb, "screen_cells.frag", in, 1, c, pc, 64, false);
        in[1] = post_view(c);
    }
    TexBackend *o = post_image(slot + 1, w, h, fmt);
    post_pass_pc(cb, "screen_filter.frag", in, 3, o, pc, sizeof pc, false);
    vk_full_barrier(cb);
    return o;
}

// The view the present samples: the game image, or its anti-aliased / upscaled version. ow x oh: the whole image's
// size in the window (its crop is drawn into the viewport).
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, double ow_d, double oh_d) {
    VkImageView v = raw_view(b);
    bool smaa = rt_antialias() == AA_SMAA && !rt_temporal_upscaler();  // (FSR 3 / 4, XeSS, DLSS anti-alias the scene themselves)
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    // The HDR picture is linear float: FSR 1's EASU/RCAS expect a gamma-encoded signal, so it stays off there.
    bool hdr_src = b->format == VK_FORMAT_R16G16B16A16_SFLOAT;
    bool fsr = !hdr_src && g_settings.upscaler == UPSCALE_FSR1 && (ow > b->width + 1 || oh > b->height + 1);  // (an upscale only)
    if (!smaa && !fsr) return v;
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    vk_frame_suspend();
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        const VkFormat f8 = hdr_src ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
        TexBackend *edges = post_image(0, b->width, b->height, f8), *weights = post_image(1, b->width, b->height, f8);
        TexBackend *out = post_image(2, b->width, b->height, f8);
        VkImageView in[3] = {v};
        post_pass(cb, "smaa_edge.frag", in, 1, edges, m, true);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass(cb, "smaa_weight.frag", wi, 3, weights, m, true);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false);
        v = post_view(out);
    }
    if (fsr) {
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *e = post_image(3, ow, oh, VK_FORMAT_R8G8B8A8_UNORM), *r = post_image(4, ow, oh, VK_FORMAT_R8G8B8A8_UNORM);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", ei, 1, e, pe, false);
        float pr[8] = {exp2f(-0.2f), 0, 0, 0, (float)ow, (float)oh};  // (sharpness 0.2 stops: AMD's default)
        VkImageView ri_[3] = {post_view(e)};
        post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
        v = post_view(r);
    }
    vk_full_barrier(cb);
    vk_frame_resume();
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pfs = -1;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || smaa != psm || fsr != pfs)
            LOG("[post] %ux%u%s%s -> %ux%u\n", b->width, b->height, smaa ? " smaa" : "", fsr ? " fsr1" : "", ow, oh);
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = smaa; pfs = fsr;
    }
    return v;
}

// ---- Colour grading (Video > Colour; runtime/color_grade.h): the LUT the settings name as a 3D texture (RGBA16F, n^3),
// read again when the setting changes. NULL: none, or its file couldn't be read (logged once per change).
static VkImageView grade_lut(int *n, float dmin[3], float dscale[3]) {
    static TexBackend t;
    static char loaded[sizeof g_settings.color_lut];
    static int size;
    static float lo[3], sc[3];
    static bool ok;
    if (strcmp(loaded, g_settings.color_lut)) {
        snprintf(loaded, sizeof loaded, "%s", g_settings.color_lut);
        ok = false;
        ColorLut *l = color_lut_load(loaded);
        if (l) {
            uint32_t m = (uint32_t)l->n;
            if (t.image && t.width != m) {
                vk_views_forget(&t);
                vk_defer_image(t.image, t.mem);
                t.image = VK_NULL_HANDLE, t.mem = VK_NULL_HANDLE;
            }
            if (!t.image) {
                VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_3D,
                                        .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {m, m, m}, .mipLevels = 1,
                                        .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
                VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
                VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &t.image, &t.mem, NULL));
                t.format = ci.format; t.width = t.height = t.depth = m; t.layers = 1; t.levels = 1;
                t.samples = 1; t.aspect = VK_IMAGE_ASPECT_COLOR_BIT; t.base_type = VK_IMAGE_VIEW_TYPE_3D;
                vk_image_init_layout(vk_upload_cmd(), t.image, t.aspect);
            }
            size_t texels = (size_t)m * m * m;
            VkSpan sp = vk_transient(texels * 8, 16);
            uint16_t *h = (uint16_t *)sp.ptr;
            for (size_t i = 0; i < texels; i++) {
                for (int c = 0; c < 4; c++) {
                    _Float16 v = (_Float16)(c < 3 ? l->rgb[i * 3 + c] : 1.0f);
                    memcpy(&h[i * 4 + c], &v, 2);
                }
            }
            // (the upload buffer: it runs before the submission's passes, and the LUT is first read inside one, the
            // scene's last draw: copies and their barriers can't be recorded in a pass)
            VkCommandBuffer cb = vk_upload_cmd();
            vk_full_barrier(cb);
            VkBufferImageCopy c = {.bufferOffset = sp.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                   .imageExtent = {m, m, m}};
            rec_CmdCopyBufferToImage(cb, sp.buf, t.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            vk_full_barrier(cb);
            size = l->n;
            for (int i = 0; i < 3; i++) lo[i] = l->dmin[i], sc[i] = 1 / (l->dmax[i] - l->dmin[i]);
            ok = true;
            color_lut_free(l);
        } else if (loaded[0]) {
            LOG("[colour] LUT \"%s\" not used (missing or unreadable)\n", loaded);
        }
    }
    if (!ok) return VK_NULL_HANDLE;
    *n = size;
    memcpy(dmin, lo, sizeof lo), memcpy(dscale, sc, sizeof sc);
    static const VkComponentMapping id = {0};
    return vk_image_view(&t, VK_IMAGE_VIEW_TYPE_3D, t.format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// Free camera (hle/freecam.c): the HUD and menus are dropped: the draws of the vertex shaders built into main (the
// HUD's, nn::ui2d), of Bootup.pack Layout/Common.sblarc's archive and the map's 2D sprites, which draw the stamps on the
// minimap (#1117; hud_patch's stamp transform) (1.9.0, by code hash).
static bool freecam_hud_drop(Prog *pr, CmdRec *r) {
    (void)r;
    extern bool freecam_active(void);
    if (!freecam_active()) return false;
    if (!pr->ui) {
        static const uint64_t k[] = {0x1bc7b1e02ba7c8bbull, 0x2efdd8529ca5a423ull,  // (Layout/Common.sblarc)
                                     0x27b9a168fe111c48ull, 0x2b40df38c66b5a98ull, 0x3ed936808eeb6e1full, 0x60671dc59c02b632ull,
                                     0xa48fc1fd1793e2c1ull, 0xaf2b24cf09619238ull, 0xc8739ce4f815596cull, 0xed9b3dd7444d10c4ull,
                                     0x31ae593407c8bdc3ull};  // (the map's 2D sprites: stamps)
        extern uint64_t shader_code_hash(const uint8_t *code, size_t max_size, int stage, uint32_t *bin_size);
        uint64_t h = shader_code_hash((const uint8_t *)(uintptr_t)pr->code[0], pr->cmax[0], STAGE_VERTEX, NULL);
        pr->ui = -1;
        for (size_t i = 0; i < sizeof k / sizeof *k; i++)
            if (k[i] == h) pr->ui = 1;
    }
    return pr->ui > 0;
}

// The grading the settings ask for, as grade.frag's push constants, and the LUT's view (or NULL). false: nothing to do
// (every setting neutral, or SAVAGEWIND_SCENE_GRADE=0): the pass doesn't run.
static bool grade_wanted(VkImageView *lut, float pc[16]) {
    *lut = VK_NULL_HANDLE;
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_SCENE_GRADE") && !atoi(getenv("SAVAGEWIND_SCENE_GRADE"));
    ColorGrade g;
    if (off || !color_grade_get(&g)) return false;
    int n = 0;
    float dmin[3] = {0, 0, 0}, dscale[3] = {1, 1, 1};
    if (g.lut_strength > 0 && !vk_look_on()) *lut = grade_lut(&n, dmin, dscale);  // (a look takes the LUT's place)
    if (!*lut) g.lut_strength = 0;
    float p[16] = {g.gain[0], g.gain[1], g.gain[2], g.contrast, g.saturation, g.lut_strength, (float)n, 0,
                   dmin[0], dmin[1], dmin[2], 0, dscale[0], dscale[1], dscale[2], 0};
    memcpy(pc, p, sizeof p);
    return *lut || g.contrast != 1 || g.saturation != 1 || g.gain[0] != 1 || g.gain[1] != 1 || g.gain[2] != 1;
}

// ---- The 3D scene at the scene -> final image composite: DLSS or FSR 1 (Video > Upscaler) and AMD CAS sharpening (Video >
// Sharpening), on the 3D image only, before the game draws its HUD over it. The 3D scene's targets are at the internal
// resolution (textures.c RS_SCENE), the final image at the window's (RS_OUT), and the game's composite draw would
// scale the scene up bilinearly. Before that draw, EASU brings the scene to its size in the final image and RCAS
// sharpens it; then CAS (RCAS after TAA), if on, sharpens the result (or the native scene, with the upscaler off), all
// in the scene's own format (10-bit: no banding); the draw then samples that at 1:1 (texture_info).
// SAVAGEWIND_SCENE_FSR=0: the game's own bilinear composite (A/B); SAVAGEWIND_SCENE_CAS=0: no sharpening whatever the
// setting. With DLSS (dlss_scene, below) NVIDIA's upscaler takes EASU's and RCAS's place (and TAA's: it is
// temporal itself); a frame it can't do gets FSR 1.
// Colour grading (Video > Colour) comes first, at the scene's own size (FSR 3 and DLSS start from the graded scene):
// the HUD is drawn after the composite and keeps its colours; frame generation's HUD-less copy and HDR10's output
// (device.c) both start from the graded image.
// The draw is the scene -> final image composite: a few vertices into the final image (RS_OUT) over most of it,
// sampling a full-size scene target (not one of its reduced steps: bloom, blur). Its scene texture, or NULL.
static NvnTexture *scene_composite(Prog *pr, CmdRec *r) {
    // BOTW draws its quick selector menus' (weapons, runes, shields) blurred scene capture quad
    // (1280x720, HoldShortCutBg) with UI shader d4fa32dabc35066c; that UI pass is not the 3D scene composite.
    if (g_cur_fs_hash == 0xd4fa32dabc35066cull) return NULL;
    NvnTexture *rt = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (!rt || r->x[2] > 6 || !pr->fi->ntex || vk_texture_scale_group(rt) != RS_OUT) return NULL;
    const float *vp = st.viewport[0];
    if (vp[2] < rt->width * 0.5f || vp[3] < rt->height * 0.5f) return NULL;  // (a composite fills most of the image)
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        // (RS_SCENE: a full-screen UI draw into the final image samples its font atlas, which passes the size test and
        // would make scene_post replace the text with the atlas's post-processed copy: only the scene is composited)
        if (!t || t == rt || t->target != 1 || vk_texture_scale_group(t) != RS_SCENE || t->width * 2 < vp[2] ||
            t->height * 2 < vp[3])
            continue;
        TexBackend *b = vk_tex(t, false);
        // (the scene's target is 10-bit or float. UI and font atlases are 8-bit, even single-channel, and can inherit
        // RS_SCENE from a like-texture: never grade/sharpen those instead of the scene)
        switch (b->format) {
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2B10G10R10_UINT_PACK32:
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            break;
        default:
            continue;
        }
        TexBackend *rb = vk_tex(rt, true);
        if (!b->image || (rb && b->image == rb->image) || b->layers != 1 || b->samples != 1 || b->depth != 1 ||
            (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) continue;
        return t;
    }
    return NULL;
}

static TexBackend *dlss_scene(VkCommandBuffer cb, TexBackend *color, uint32_t ow, uint32_t oh);  // (below)
static bool dlss_wanted(void);

// HDR: BOTW's scene tonemap, matched by its fragment shader's own constants and its two float scene/bloom textures,
// independent of the draw's target. The draw uses the variant with the replacement shader (hdr.c).
static Prog *tonemap_prog_build(Prog *pr, char *src);
static struct { Prog *pr; int scene_slot, glow_slot; } tonemap_slots[8];  // (what a look's program is built from)
static void hdr_make_tonemap_prog(Prog *pr) {
    if (pr->hdr || pr->hdr_tried) return;
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_HDR_TONEMAP") && !atoi(getenv("SAVAGEWIND_HDR_TONEMAP"));
    if (off) return;
    static int why;
    if (!pr->fi || !pr->fi->msl) return;
    if (pr->fi->ntex != 2) return;
    if (pr->fi->out_mask & ~0xFu) {
        pr->hdr_tried = true;
        if (why++ < 8) LOG("[hdr] tonemap candidate: out_mask %x\n", pr->fi->out_mask);
        return;
    }
    if (pr->fi->writes_depth) {
        pr->hdr_tried = true;
        return;
    }
    const char *msl = pr->fi->msl;
    // BOTW's tonemap: 0.2989 red, the compiler constants' green/blue weights, -1.442695, 10000, 2/3 and the grade.
    // (The translated shader spells them as float bit patterns.)
    bool curve = strstr(msl, "0x3e99096c") && strstr(msl, "0xbfb8aa3b") && strstr(msl, "0x461c4000") &&
                 strstr(msl, "0x3f2aaaab");
    if (!curve) {
        pr->hdr_tried = true;  // (this program is not the tonemap: the shader source does not change)
        return;
    }
    int scene_slot = -1, glow_slot = -1;
    for (int i = 0; i < 2; i++) {
        if (pr->fi->tex[i].type != TEXTYPE_2D) return;
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        if (!t) return;
        TexBackend *b = vk_tex(t, false);
        if (scene_slot < 0 && t->width >= 512 && t->height >= 256 && b && b->image &&
            (b->format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || b->format == VK_FORMAT_A2B10G10R10_UINT_PACK32 ||
             b->format == VK_FORMAT_R16G16B16A16_SFLOAT || b->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32))
            scene_slot = i;
        else if (glow_slot < 0)
            glow_slot = i;
    }
    if (scene_slot < 0 || glow_slot < 0) return;  // (this draw binds something else; a later one may be the composite)
    char *src = vk_hdr_tonemap_source(msl, scene_slot, glow_slot, NULL);
    if (!src) {
        pr->hdr_tried = true;
        static int told;
        if (told++ < 8) LOG("[hdr] the game's tonemap shader was not recognised (fs %llx); its tonemap stays SDR\n",
                            (unsigned long long)pr->code[1]);
        return;
    }
    Prog *h = tonemap_prog_build(pr, src);
    if (!h) {
        pr->hdr_tried = true;  // (a shader the driver refused: keep the game's tonemap, don't retry every draw)
        LOG("[hdr] the HDR tonemap failed to compile; the game's tonemap stays\n");
        return;
    }
    for (size_t i = 0; i < sizeof tonemap_slots / sizeof *tonemap_slots; i++)
        if (!tonemap_slots[i].pr) {
            tonemap_slots[i].scene_slot = scene_slot, tonemap_slots[i].glow_slot = glow_slot, tonemap_slots[i].pr = pr;
            break;
        }
    pr->hdr = h;
    LOG("[hdr] the game's tonemap runs as the HDR tonemap (fs %llx)\n", (unsigned long long)pr->code[1]);
}

// The tonemap's program with another fragment shader (vk_hdr_tonemap_source; ours from here on). NULL when it can't be made.
static Prog *tonemap_prog_build(Prog *pr, char *src) {
    if (!src) return NULL;
    ShaderInfo *fi = malloc(sizeof *fi);
    Prog *h = calloc(1, sizeof *h);
    if (!fi || !h) {
        free(fi);
        free(h);
        free(src);
        return NULL;
    }
    *fi = *pr->fi;
    fi->msl = src;
    fi->hdr = true;  // (its program layout carries vk_hdr_params' push constants)
    h->vi = pr->vi;
    h->fi = fi;
    memcpy(h->code, pr->code, sizeof h->code);
    memcpy(h->cmax, pr->cmax, sizeof h->cmax);
    h->vkey = pr->vkey;
    h->fkey = pr->fkey;
    h->vs_uses_vid = pr->vs_uses_vid;
    atomic_store(&h->state, 0);
    compile_program(h);
    if (atomic_load(&h->state) != 1) {
        free(src);
        free(fi);
        free(h);
        return NULL;
    }
    return h;
}

// The program the tonemap's draw runs in place of its own: the chosen look's, built at its first draw and kept for the run
// (going back to it costs nothing), else pr->hdr. A look the driver refuses leaves the picture as without one.
static Prog *scene_look(Prog *pr) {
    if (!vk_look_on()) return pr->hdr;
    static struct { Prog *pr, *made; int look; } kept[64];
    static int n;
    int look = g_settings.color_look;
    for (int i = 0; i < n; i++)
        if (kept[i].pr == pr && kept[i].look == look) return kept[i].made ? kept[i].made : pr->hdr;
    const Look *l = look_at(look);
    if (!l || n == (int)(sizeof kept / sizeof *kept)) return pr->hdr;
    Prog *made = NULL;
    uint64_t t0 = SDL_GetTicksNS();
    for (size_t i = 0; i < sizeof tonemap_slots / sizeof *tonemap_slots; i++)
        if (tonemap_slots[i].pr == pr)
            made = tonemap_prog_build(pr, vk_hdr_tonemap_source(pr->fi->msl, tonemap_slots[i].scene_slot, tonemap_slots[i].glow_slot, l));
    LOG(made ? "[colour] look \"%s\": its shader made in %.1f ms\n" : "[colour] look \"%s\" can't be used here (%.1f ms): the game's own picture stays\n",
        l->id, (double)(SDL_GetTicksNS() - t0) / 1e6);
    kept[n].pr = pr, kept[n].look = look, kept[n].made = made;
    n++;
    return made ? made : pr->hdr;
}
static bool mvec_scene_view(Prog *pr, CmdRec *r, NvnTexture **taa_t, TexBackend **taa);
static TexBackend *fsr3_scene(VkCommandBuffer cb, TexBackend *b, uint32_t ow, uint32_t oh);

static float fg_ysign(void);
static bool invert4(const double *m, double *o);
static int cam_best(uint32_t w, uint32_t h);
static TexBackend *cam_depth(uint32_t w, uint32_t h);
static bool scene_camera_and_depth(uint32_t w, uint32_t h, TexBackend **out_db, float inv_proj[16], float *out_near,
                                   float *out_far);
static bool scene_camera_world(uint32_t w, uint32_t h, TexBackend **out_db, float inv_vp[16], float cam_pos[3], float out_vp[16]);

static _Atomic int xess_failed;  // (xess_run: XeSS is not used again this run)

// The thin line around them, over the finished scene (at its size in the window, after the upscaler).
static TexBackend *outline_pass(VkCommandBuffer cb, TexBackend *db, VkImageView src, uint32_t w, uint32_t h, VkFormat fmt, bool mirrored) {
    static const float colour[OUTLINE_COLOURS][3] = {  // (settings.h OUTLINE_*: linear light)
        {0, 0, 0}, {1, .05f, .04f}, {1, .30f, .02f}, {1, .80f, .05f}, {.10f, .90f, .12f}, {.03f, .85f, 1}, {.07f, .22f, 1}, {1, .12f, .60f}, {1, 1, 1}};
    if (!(db->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) return NULL;
    const float *e = colour[g_settings.outline_enemies], *i = colour[g_settings.outline_items];
    float pc[16] = {(float)w, (float)h, (float)db->width, (float)db->height, (float)g_settings.outline_width * (float)h / 1080.0f,
                    OUTLINE_SHIFT, mirrored, 0, e[0], e[1], e[2], g_settings.outline_enemies != 0, i[0], i[1], i[2], g_settings.outline_items != 0};
    VkImageView in[2] = {src, vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, 0, 1, (VkComponentMapping){0}, VK_IMAGE_ASPECT_STENCIL_BIT)};
    TexBackend *o = post_image(60, w, h, fmt);
    vk_full_barrier(cb);
    gp_mark(cb, "outlines");
    post_pass_pc(cb, "outline.frag", in, 2, o, pc, sizeof pc, false);
    vk_full_barrier(cb);
    return o;
}

// Vignette (1) and film grain (2): on the finished scene, at its final size. Before TAA or an upscaler, the grain would be
// averaged away and would disturb their history. Returns the image they leave, `out` (NULL: still `src`) without them.
// (functions of their own: scene_post keeps its shape, and with it its data in the PGO profile)
static int scene_finish_wanted(void) { return (g_settings.vignette ? 1 : 0) | (g_settings.film_grain ? 2 : 0); }
static TexBackend *scene_finish(VkCommandBuffer cb, int which, TexBackend *out, VkImageView src, uint32_t w, uint32_t h, VkFormat fmt) {
    if (which & 1) {
        TexBackend *v = post_image(61, w, h, fmt);
        float pv[8] = {1.0f / (float)w, 1.0f / (float)h, 0.28f};
        VkImageView vi[3] = {out ? post_view(out) : src};
        gp_mark(cb, "vignette");
        post_pass(cb, "vignette.frag", vi, 1, v, pv, false);
        out = v;
    }
    if (which & 2) {
        TexBackend *g = post_image(62, w, h, fmt);
        float pg[8] = {(float)(renderer_present_count() & 127), 0.022f};
        VkImageView gi[3] = {out ? post_view(out) : src};
        gp_mark(cb, "film grain");
        post_pass(cb, "film_grain.frag", gi, 1, g, pg, false);
        out = g;
    }
    return out;
}

// Finer ambient occlusion and the volumetric fog, over the scene b (src: its picture so far). Both read the frame's own
// depth, which TAA and the upscalers move by part of a pixel every frame, so they come before them: laid over TAA's
// output, the fog and its light shafts moved to and fro along the edges of far cliffs (#1942). NULL: neither drawn.
static bool scene_fog_wanted(void) { return g_settings.volumetric_fog && !game_place_interior(); }  // (its light is the open sky's)
static TexBackend *scene_air(VkCommandBuffer cb, TexBackend *b, VkImageView src, bool ao, bool fog) {
    static const VkComponentMapping id = {0};
    uint32_t w = b->width, h = b->height;
    TexBackend *out = NULL, *ao_db = NULL, *fog_db = NULL;
    float ao_inv_proj[16], ao_near = 0, ao_far = 0, fog_inv_vp[16], fog_vp[16], fog_cam[3];
    bool ao_ok = ao && scene_camera_and_depth(w, h, &ao_db, ao_inv_proj, &ao_near, &ao_far);
    bool fog_ok = fog && fog_light_now() && scene_camera_world(w, h, &fog_db, fog_inv_vp, fog_cam, fog_vp);
    if (ao_ok) {
        bool gtao_half = g_settings.finer_ao == FINER_AO_HALF;
        uint32_t aw = gtao_half ? (w + 1) / 2 : w;
        uint32_t ah = gtao_half ? (h + 1) / 2 : h;
        TexBackend *ao_raw = post_image(36, aw, ah, VK_FORMAT_R8_UNORM);
        TexBackend *ao_out = post_image(37, w, h, b->format);
        VkImageView dv = vk_image_view(ao_db, VK_IMAGE_VIEW_TYPE_2D, ao_db->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
        float gpc_ao[24];
        memcpy(gpc_ao, ao_inv_proj, 64);
        gpc_ao[16] = (float)w; gpc_ao[17] = (float)h;
        gpc_ao[18] = fg_ysign(); gpc_ao[19] = nvn_depth_mode() == 0 ? 1.0f : 0.0f;
        gpc_ao[20] = ao_near; gpc_ao[21] = ao_far; gpc_ao[22] = 0.85f; gpc_ao[23] = 0.85f;
        gp_mark(cb, "GTAO");
        post_pass_pc(cb, gtao_half ? "gtao_half.frag" : "gtao.frag", &dv, 1, ao_raw, gpc_ao, sizeof gpc_ao, false);
        VkImageView ai[3] = {src, post_view(ao_raw), dv};
        float apc[8] = {(float)w, (float)h, (float)aw, (float)ah, 0.85f, 120.0f, 0, 0};
        post_pass_pc(cb, gtao_half ? "gtao_apply_half.frag" : "gtao_apply.frag", ai, 3, ao_out, apc, sizeof apc, false);
        src = post_view(out = ao_out);
    }
    if (fog_ok) {
        TexBackend *fog_out = post_image(55, w, h, b->format);
        VkImageView dv = vk_image_view(fog_db, VK_IMAGE_VIEW_TYPE_2D, fog_db->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
        VkImageView fi[2] = {src, dv};
        float fpc[32];
        memcpy(fpc, fog_inv_vp, 64);
        memcpy(fpc + 16, fog_cam, 12);
        fpc[19] = fog_light.sun[0], fpc[27] = fog_light.sun[1], fpc[31] = fog_light.sun[2];
        VkHdrParams white;
        vk_hdr_params(&white);
        float ysign = fg_ysign();
        float sx = fog_cam[0] + fog_light.dir[0] * 1000.0f;
        float sy = fog_cam[1] + fog_light.dir[1] * 1000.0f;
        float sz = fog_cam[2] + fog_light.dir[2] * 1000.0f;
        float cw = fog_vp[12] * sx + fog_vp[13] * sy + fog_vp[14] * sz + fog_vp[15];
        bool sun_ok = cw > 0.01f && g_settings.light_shafts;
        float sun_uv_x = 0.5f, sun_uv_y = 0.5f;
        if (sun_ok) {
            float cx = (fog_vp[0] * sx + fog_vp[1] * sy + fog_vp[2] * sz + fog_vp[3]) / cw;
            float cy = (fog_vp[4] * sx + fog_vp[5] * sy + fog_vp[6] * sz + fog_vp[7]) / cw;
            sun_uv_x = cx * 0.5f + 0.5f;
            sun_uv_y = (cy * ysign) * 0.5f + 0.5f;
            if (sun_uv_x < -0.75f || sun_uv_x > 1.75f || sun_uv_y < -0.75f || sun_uv_y > 1.75f) sun_ok = false;
        }
        int flags = (nvn_depth_mode() == 0 ? 1 : 0) | (g_settings.tone_mapper ? 2 : 0) | (ysign < 0.0f ? 4 : 0) | (sun_ok ? 8 : 0);
        fpc[20] = white.v[0];
        fpc[21] = sun_uv_x;
        fpc[22] = sun_uv_y;
        fpc[23] = (float)flags;
        memcpy(fpc + 24, fog_light.dir, 12);
        memcpy(fpc + 28, fog_light.air, 12);
        gp_mark(cb, "volumetric fog");
        static char with_look[LOOK_MOST + 1][16];  // (post_pipeline knows a shader by its name's address)
        const char *fs = "volfog.frag";
        if (vk_look_on() && look_at(g_settings.color_look)) {
            char *n = with_look[g_settings.color_look];
            if (!*n) snprintf(n, sizeof with_look[0], "volfog.frag.%d", g_settings.color_look);
            fs = n;
        }
        post_pass_pc(cb, fs, fi, 2, fog_out, fpc, sizeof fpc, false);
        out = fog_out;
    }
    return out;
}

static void scene_post(Prog *pr, CmdRec *r) {
    scene_up.t = NULL;
    if (g_settings.upscaler == UPSCALE_XESS && atomic_load(&xess_failed)) {
        g_settings.upscaler = upscaler_available(UPSCALE_FSR3) ? UPSCALE_FSR3 : UPSCALE_FSR1;
        LOG("[xess] failed: FSR %s instead\n", g_settings.upscaler == UPSCALE_FSR3 ? "3" : "1");
    }
    NvnTexture *taa_t = NULL;
    TexBackend *taa = NULL;  // (TAA's output for the scene taa_t: what FSR 1 and CAS start from)
    if (mvec_enabled() && mvec_scene_view(pr, r, &taa_t, &taa)) return;
    static int fsr_on = -1, cas_on = -1;
    if (fsr_on < 0) fsr_on = getenv("SAVAGEWIND_SCENE_FSR") ? atoi(getenv("SAVAGEWIND_SCENE_FSR")) : 1;
    if (cas_on < 0) cas_on = getenv("SAVAGEWIND_SCENE_CAS") ? atoi(getenv("SAVAGEWIND_SCENE_CAS")) : 1;
    bool dlss = dlss_wanted();
    bool ao = g_settings.finer_ao;
    bool deband = g_settings.debanding;
    int fin = scene_finish_wanted();
    bool fog = scene_fog_wanted();
    bool fsr = fsr_on && g_settings.upscaler == UPSCALE_FSR1, cas = cas_on && g_settings.sharpening > 0;
    // (once a frame: this runs for every draw, and only the scene's composite uses it)
    static uint64_t grade_frame = ~0ull;
    static VkImageView lut;
    static float gpc[16];
    static bool grade;
    if (grade_frame != renderer_present_count()) {
        grade_frame = renderer_present_count();
        grade = grade_wanted(&lut, gpc);
    }
    bool mirror = rt_mirror();
    int filter = filter_in_scene();
    bool fsr3 = fsr_on && rt_fsr3() && mvec_enabled();  // (FSR 3 / 4: their own sharpening, RCAS, in place of CAS)
    bool xess = fsr_on && rt_xess() && mvec_enabled();  // (XeSS: the same inputs, its own anti-aliasing)
    if (!fsr3 && !xess && !dlss) rt_jitter_set_phases(8);  // (theirs: set by fsr3_scene, dlss_scene)
    // (Render scale over 100%: the scene larger than its place in the final image, brought down to it below)
    bool big = OPT_ON(SCENE_AREA_DOWN) && render_scale_now() > RSCALE_100;
    if (!dlss && !fsr && !cas && !taa && !fsr3 && !xess && !grade && !ao && !fog && !(deband | fin) && !mirror && !big && !filter && !outlines_on()) return;
    NvnTexture *t = scene_composite(pr, r), *rt = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (!t) return;
    const float *vp = st.viewport[0];
    float osx, osy;
    renderer_texture_scale(rt, &osx, &osy);
    uint32_t ow = (uint32_t)lroundf(vp[2] * osx), oh = (uint32_t)lroundf(vp[3] * osy);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    {
        TexBackend *b = vk_tex(t, false);
        // (else at its size in the window already; FSR 3: FSR 1 for a frame it can't do, its first)
        bool smaller = ow > b->width + 1 || oh > b->height + 1;
        bool up = (fsr || fsr3 || xess) && smaller;
        // Render scale over 100% (supersampling): the game's composite took the larger scene down to the window with
        // one bilinear tap per pixel, and at 125% and 150% that weighs the scene's pixels unevenly (at 125% two rows
        // and columns in five count a sixth more than the other three, at 150% one in three a third less), and a lone
        // bright pixel lands whole in one window pixel or spread over four: far detail smaller than a pixel - a tower's
        // glowing markings and lattice - pulsed and flickered as it moved across them (#1720), the very thing
        // supersampling should take away. The scene is averaged over each window pixel's area instead (area_down.frag),
        // each of its pixels counting by how much of it lies there, and the composite samples that at 1:1. Exactly 2x
        // (200%) the tap is a 2x2 average already: left to it. OPT SCENE_AREA_DOWN off: the composite's bilinear tap
        // again.
        bool down = big && !up && b->width >= ow && b->height >= oh && (b->width > ow + 1 || b->height > oh + 1) &&
                    !(b->width == 2 * ow && b->height == 2 * oh);
        // (DLSS also at the window's size: DLAA, its anti-aliasing at 1x (Native, or Dynamic at full size); not on a
        //  scene larger than the window - Render scale over 100% - which NGX can't take: the game's composite then)
        dlss = dlss && b->width <= ow && b->height <= oh;
        if (t != taa_t || dlss) taa = NULL;
        scene_mip_bias = (taa || fsr3 || xess || dlss) && ow && b->width ? log2f((float)b->width / (float)ow) - 1.0f : 0.0f;
        static const char *bias_env = (const char *)1;  // (testing) SAVAGEWIND_MIP_BIAS=<levels>: in place of that
        if (bias_env == (const char *)1) bias_env = getenv("SAVAGEWIND_MIP_BIAS");
        if (bias_env && (taa || fsr3 || xess || dlss)) scene_mip_bias = (float)atof(bias_env);
        bool air_ok = (ao || fog) && !taa;  // (with TAA they are in the picture it was given)
        TexBackend *lines = outlines_on() ? cam_depth(b->width, b->height) : NULL;  // (the depth image with the things' bits)
        FilterDepth fd = {.mirrored = mirror};
        if (filter == FILTER_GLASSES) {  // (no world camera - the title, a menu -: flat)
            TexBackend *zb = NULL;
            float zn, zf;
            if (scene_camera_and_depth(b->width, b->height, &zb, fd.inv_proj, &zn, &zf))
                fd.view = vk_image_view(zb, VK_IMAGE_VIEW_TYPE_2D, zb->format, 0, 1, 0, 1, (VkComponentMapping){0}, VK_IMAGE_ASPECT_DEPTH_BIT);
            else filter = FILTER_OFF;
        }
        if (!up && !dlss && !cas && !taa && !fsr3 && !xess && !grade && !air_ok && !(deband | fin) && !mirror && !down && !filter && !lines) return;
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, b->format, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return;
        vk_end_pass();
        VkCommandBuffer cb = vk_cmd();
        static const VkComponentMapping id = {0};
        VkImageView src = taa ? post_view(taa) : vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        uint32_t w = b->width, h = b->height;
        TexBackend *out = taa, *in = b;
        TexBackend *air = air_ok ? scene_air(cb, b, src, ao, fog) : NULL;
        if (air) src = post_view(air), out = in = air;
        if (grade) {
            TexBackend *g = post_image(32, w, h, b->format);
            VkImageView gi[3] = {src, lut};
            gp_mark(cb, "colour grading%s", lut ? " + LUT" : "");
            post_pass_pc(cb, lut ? "grade_lut.frag" : "grade.frag", gi, lut ? 2 : 1, g, gpc, sizeof gpc, false);
            src = post_view(g);
            out = in = g;
        }
        if (deband) {
            TexBackend *db_out = post_image(54, w, h, b->format);
            float dpc[8] = {1.0f / (float)w, 1.0f / (float)h, (float)(renderer_present_count() & 63), 0.018f, 0, 0, 0, 0};
            gp_mark(cb, "debanding");
            post_pass(cb, "deband.frag", &src, 1, db_out, dpc, false);
            src = post_view(db_out);
            out = in = db_out;
        }
        TexBackend *f3 = (fsr3 || xess) ? fsr3_scene(cb, in, ow, oh) : NULL;  // (FSR 3 / 4 / XeSS: fsr3_scene picks)
        if (f3) {
            src = post_view(f3);
            out = f3;
            w = ow; h = oh;
            up = cas = down = false;
        } else if (!up && !dlss && !cas && !taa && !grade && !air_ok && !(deband | fin) && !mirror && !down && !filter && !lines) {
            // (xess is not in this test: when it is the mode in use, frs3_scene returning nothing means the frame had
            // no motion vectors yet - the first one after switching to it - and the game's own composite is drawn
            // instead. Leaving the function here with no output image set crashed on the next draw that sampled the
            // scene; the post path goes on and samples `in` as it is.)
            return;
        }
        if (dlss) {
            gp_mark(cb, "scene DLSS");
            TexBackend *o = dlss_scene(cb, in, ow, oh);
            if (o) {
                src = post_view(o);
                out = o;
                w = ow; h = oh;
            } else {
                dlss = false, up = true;  // (FSR 1 for this frame)
            }
        }
        if (up) {
            gp_mark(cb, "scene FSR 1");
            TexBackend *e = post_image(5, ow, oh, b->format), *o = post_image(6, ow, oh, b->format);
            float iw = (float)b->width, ih = (float)b->height;
            // (the scene is linear light - the composite gamma-encodes it -: EASU and RCAS work on its gamma 2.0 in
            // between, b.z = 1; SAVAGEWIND_SCENE_FSR_LINEAR=1: in linear light, as before)
            static int lin = -1;
            if (lin < 0) lin = getenv("SAVAGEWIND_SCENE_FSR_LINEAR") != NULL;
            float g2 = lin ? 0.0f : 1.0f;
            float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih, g2};
            VkImageView in[3] = {src};
            post_pass(cb, "easu.frag", in, 1, e, pe, false);
            // (sharpness in stops: AMD's default 0.2. With Sharpening on, a CAS pass followed at the full size, a
            // second sharpener over this one (0.18 ms of the Steam Deck's GPU a frame): the setting goes into RCAS
            // instead, from 0.2 stops at 0 down to 0 stops, its sharpest, at 10, and no CAS pass follows.
            // OPT FSR1_ONE_SHARPEN off: both passes, as before)
            bool one = cas && OPT_ON(FSR1_ONE_SHARPEN);
            float stops = one ? 0.2f * (1.0f - g_settings.sharpening / 10.0f) : 0.2f;
            float pr_[8] = {exp2f(-stops), 0, 0, 0, (float)ow, (float)oh, g2};
            VkImageView ri[3] = {post_view(e)};
            post_pass(cb, "rcas.frag", ri, 1, o, pr_, false);
            src = post_view(o);
            out = o;
            w = ow; h = oh;
            if (one) cas = false;
        }
        if (cas) {  // (after TAA: RCAS, as FSR 3 sharpens, its noise term keeping the residual flicker from being
                    //  pushed up the way CAS did; its strength FSR 3's: 2 - 2 x sharpness stops. Without TAA: CAS
                    //  with that noise measure, so far detail the camera can't resolve doesn't turn into flickering
                    //  dots, #1720. OPT CAS_NOISE off: CAS as before)
            TexBackend *c = post_image(7, w, h, b->format);
            float sh = g_settings.sharpening / 10.0f;
            float pc[8] = {taa ? exp2f(-(2.0f - 2.0f * sh)) : sh, OPT_ON(CAS_NOISE) ? 1.0f : 0.0f, 0, 0, (float)w, (float)h};
            VkImageView ci[3] = {src};
            post_pass(cb, taa ? "rcas.frag" : "cas.frag", ci, 1, c, pc, false);
            out = c;
        }
        if (down) {  // (last before the mirror: TAA, colour grading and sharpening keep working at the scene's size)
            gp_mark(cb, "scene area down");
            TexBackend *d = post_image(5, ow, oh, b->format);
            float pd[8] = {(float)w / (float)ow, (float)h / (float)oh, 0, 0, (float)w, (float)h};
            VkImageView di[3] = {cas ? post_view(out) : src};
            post_pass(cb, "area_down.frag", di, 1, d, pd, false);
            out = d;
            w = ow; h = oh;
        }
        out = scene_finish(cb, fin, out, src, w, h, b->format);
        // Mirrored world: the finished scene flipped left to right, a mirrored blit into post image 38. Last, so that
        // TAA, DLSS, FSR 3 / 4 and XeSS take the game's unflipped scene with its unflipped depth and motion vectors and
        // keep their history as it is (the game's target and the upscalers' outputs left as they are). A format the GPU
        // can't blit: the scene unflipped, this frame.
        if (mirror) {
            TexBackend *from = out ? out : in;
            TexBackend *m = post_image_ex(38, w, h, from->format, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            if (m && mirror_blit_ok(from) && mirror_blit_ok(m)) {
                gp_mark(cb, "mirrored world");
                mirror_blit(cb, from, m);
                out = m;
            }
        }
        if (lines) {
            TexBackend *l = outline_pass(cb, lines, out ? post_view(out) : src, ow, oh, b->format, mirror);
            if (l) out = l, w = ow, h = oh;
        }
        if (filter) {  // (at the scene's size in the window, whatever it was rendered at, and after the upscaler)
            bool up_rows = fg_ysign() > 0;
            out = screen_filter(cb, filter, out ? post_view(out) : src, NULL, up_rows, up_rows, true, ow, oh, b->format,
                                filter == FILTER_GLASSES ? &fd : NULL, 58);
            w = ow; h = oh;
        }
        vk_full_barrier(cb);
        {   // (debug) SAVAGEWIND_SCENE_POST_DUMP=<frame> (counted as SAVAGEWIND_SHOT_AT): that frame's scene, its EASU
            // and its RCAS output
            extern uint64_t framepace_script_frame(uint64_t presented);
            static long long dump_at = -2;
            if (dump_at == -2) dump_at = getenv("SAVAGEWIND_SCENE_POST_DUMP") ? atoll(getenv("SAVAGEWIND_SCENE_POST_DUMP")) : -1;
            if (dump_at >= 0 && framepace_script_frame(renderer_present_count() + 1) >= (uint64_t)dump_at) {
                LOG("[post] scene dump at frame %llu\n", (unsigned long long)renderer_present_count());
                dump_at = -1;
                SDL_CreateDirectory("build/frames");
                save_view_png(b, vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT),
                              "build/frames/scene_in.png");
                if (up) save_view_png(post_image(5, ow, oh, b->format), post_view(post_image(5, ow, oh, b->format)),
                                      "build/frames/scene_easu.png");
                if (out) save_view_png(out, post_view(out), "build/frames/scene_out.png");
                cb = vk_cmd();
            }
        }
        // (nothing drawn after all: outlines were all there was to do and the camera's depth image has no stencil, or the
        // mirror's blit isn't possible. The composite samples the game's own scene, #1930)
        if (!out) return;
        scene_up.t = t;
        scene_up.img = out;
        scene_up.sx = (float)w / (float)t->width;
        scene_up.sy = (float)h / (float)t->height;
        static uint32_t lw, lh, low, loh;
        static int lcas = -1, lgrade = -1;
        static bool ltaa, lf3;
        static int lups = -1;  // (FSR 3, FSR 4 and XeSS all go through f3: a switch between them at one size is logged too, #1610)
        int ups = f3 ? (int)g_settings.upscaler : -1;
        if (b->width != lw || b->height != lh || w != low || h != loh || g_settings.sharpening != lcas || !!taa != ltaa ||
            !!f3 != lf3 || grade != lgrade || ups != lups)
            LOG("[post] scene %ux%u%s%s%s%s -> %ux%u%s (format %d)\n", b->width, b->height, grade ? " graded" : "",
                taa ? " taa" : "", dlss ? " dlss" : up ? " fsr1" : down ? " area" : "",
                !f3 ? "" : ups == UPSCALE_FSR4 ? " fsr4" : ups == UPSCALE_XESS ? " xess" : " fsr3", w, h, cas ? taa ? " rcas" : " cas" : "", b->format);
        lw = b->width; lh = b->height; low = w; loh = h; lcas = g_settings.sharpening; ltaa = !!taa; lf3 = !!f3; lgrade = grade; lups = ups;
        return;
    }
}

// ================================================================== frame generation (Video > Frame generation)
// AMD FSR 3 frame interpolation (framegen.cpp) makes a frame between each two the game draws, from the two frames'
// final images, the newer one's 3D scene depth, its HUD-less image and motion vectors made here from the camera
// (BOTW has none). device.c presents it, then the game's frame half a frame later. See docs/SAVAGE-WIND.md.
//   - The camera: the world's draws into the 3D scene's depth read a context constant buffer (c3) that holds, as
//     floats, the view (0-11, 3x4 rows), view-projection (12-27), projection (28-43, OpenGL style), the camera's own
//     matrix (44-55: right, up, back, position in its columns) and near / far (56, 57). The world camera's is the
//     one with a perspective projection (row 3 = 0 0 -1 0) and the far plane over 10000 (25000; the HUD's layers and
//     the menus' are 10000), on the depth target the most draws use.
//   - The HUD-less image: the composite's target right after the scene -> final image composite (scene_composite),
//     before the next draw, which is the HUD's first; converted as the game converts it into the presented image
//     (fg_copy_hudless).
//   - The motion vectors (fg_mv.frag): each pixel's depth back to a point in the world with this frame's
//     view-projection, and that point through the previous frame's: where it was. Camera motion only: what moves by
//     itself (Link, enemies, grass in the wind, water) gets the vectors of a still object there, and the
//     interpolation's optical flow has to make up the rest.
static void save_view_png(TexBackend *b, VkImageView src, const char *path);
volatile int g_fg_want;  // device.c: frame generation is wanted for the frame being drawn
void vk_wait_idle_for_contexts(void);  // (device.c)

enum { FG_CAMERA_FLOATS = 58 };
static struct {
    NvnTexture *out_rt, *scene;  // the image the scene was composited into this frame, and the scene
    VkFormat present_format;     // the presented image's (the HUD-less copy is made in it)
    bool copy_pending, hudless_ok;
    bool hud_clear, hud_on;      // out_rt's alpha is to be set to 1 before the HUD's first draw; it was: it holds the HUD's
    struct { NvnTexture *depth; uint64_t cb; int draws; float m[FG_CAMERA_FLOATS], link[3]; bool has_link; } cand[4];
    int ncand;
    double prev_vp[16];
    float prev_pos[3], prev_fwd[3], prev_link[3];
    bool have_prev_link;
    bool have_prev;
    uint64_t frame_id, last_ns;
} fg;

// Its own images (with storage use, which post_image's lack): 0 the HUD-less copy, 1 motion vectors, 2..4 the
// interpolated frames (DLSS's multi frame generation: up to 3)
static TexBackend *fg_image(int i, uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage) {
    static TexBackend img[17];  // (0 the HUD-less copy, 1 the camera's motion vectors, 2-4 the generated frames, 5 / 6 the
                                //  final and HUD-less images unflipped with Mirrored world, 7 / 8 the final and HUD-less
                                //  images in PQ and 9-11 the generated frames back in float, with HDR: vk_fg_generate; 12 the HUD's opacity, 13 the HUD's layer and 14-16 the generated frames with the HUD for DLSS)
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h || d->format != f)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                                .imageType = VK_IMAGE_TYPE_2D, .format = f, .extent = {w, h, 1}, .mipLevels = 1,
                                .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | usage};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

static VkFormat unorm_of(VkFormat f) {  // (the bytes as written: an sRGB image is interpolated as stored)
    return f == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : f;
}

static VkFormat srgb_of(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_UNORM ? VK_FORMAT_R8G8B8A8_SRGB : f == VK_FORMAT_B8G8R8A8_UNORM ? VK_FORMAT_B8G8R8A8_SRGB : f;
}

static void fg_copy_hudless(void) {
    fg.copy_pending = false;
    fg.hud_clear = fg.hud_on = false;
    TexBackend *s = fg.out_rt ? vk_tex(fg.out_rt, true) : NULL;
    if (!s || !s->image || s->aspect != VK_IMAGE_ASPECT_COLOR_BIT || s->layers != 1 || s->samples != 1) return;
    // (as the presented image has it: BOTW draws the HUD into a linear 10-bit image, then draws that into the 8-bit sRGB
    // one it presents, read here through a UNORM view. A draw too: a blit's sRGB encoding may round another way (on a
    // Radeon RX 9070 a quarter of the pixels came out 1 lower), and generation takes what differs for the HUD.
    // Found by valentderah's totk-pc-recomp, MIT)
    TexBackend *d = fg_image(0, s->width, s->height, srgb_of(fg.present_format ? fg.present_format : VK_FORMAT_R8G8B8A8_UNORM),
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    VkImageView sv = post_view(s);
    static const float none[4];
    post_pass_pc(cb, "fg_hudless.frag", &sv, 1, d, none, sizeof none, false);
    vk_full_barrier(cb);
    st.rt_dirty = true;
    fg.hudless_ok = true;
    fg.hud_clear = g_fg_want == FG_DLSS && s->hdr_upgraded && vk_fg_alpha_wanted();
}

// (the HUD's opacity, exactly: the image's alpha set to 1 after the HUD-less copy, and each HUD draw's blending multiplies
// it by 1 - its own alpha, draw_)
static void fg_before_draw(void) {
    if (fg.copy_pending) fg_copy_hudless();
    if (!fg.hud_clear || !st.rt.ncolor || st.rt.color[0] != fg.out_rt) return;
    static const float one[4] = {1, 1, 1, 1};
    static const int32_t all[4] = {0, 0, 16384, 16384};
    int32_t sc[4];
    fg.hud_clear = false;
    fg.hud_on = true;
    memcpy(sc, st.scissor[0], sizeof sc);
    memcpy(st.scissor[0], all, sizeof all);
    clear(0, 0, one, 0x8, false, 0, false, 0, 0);
    memcpy(st.scissor[0], sc, sizeof sc);
}

// The Camera Rune's picture in full resolution (Options > album_hq_export; hle/photo.c). At the shutter the game shrinks the
// finished image, at the output resolution and with nothing of the interface on it yet, to the 854x480 its album keeps.
// The image it shrinks is kept here until the player saves the picture (or takes another).
static TexBackend album_img;
static bool album_held;

static void album_let_go(void) {
    if (album_img.image) {
        vk_views_forget(&album_img);
        vk_defer_image(album_img.image, album_img.mem);
    }
    memset(&album_img, 0, sizeof album_img);
    album_held = false;
}

static void album_before_draw(Prog *pr, CmdRec *r) {
    NvnTexture *rt = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (!g_settings.album_hq_export || !rt || rt->width != 854 || rt->height != 480 || r->x[2] > 6) return;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        if (!t || t->target != 1 || vk_texture_scale_group(t) != RS_OUT || t->width <= rt->width) continue;
        TexBackend *s = vk_tex(t, false);
        if (!s || !s->image || s->aspect != VK_IMAGE_ASPECT_COLOR_BIT || s->layers != 1 || s->samples != 1) continue;
        album_let_go();
        // (linear, as the interface is drawn on it: a blit into an sRGB image encodes it as the presented one is)
        VkFormat f = VK_FORMAT_R8G8B8A8_SRGB;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                                .imageType = VK_IMAGE_TYPE_2D, .format = f, .extent = {s->width, s->height, 1}, .mipLevels = 1,
                                .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        TexBackend *d = &album_img;
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) {
            LOG("[photo] no video memory for the full picture (%ux%u)\n", s->width, s->height);
            memset(d, 0, sizeof *d);
            return;
        }
        d->format = f; d->width = s->width; d->height = s->height; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_end_pass();
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        vk_full_barrier(cb);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .srcOffsets = {{0, 0, 0}, {(int32_t)s->width, (int32_t)s->height, 1}},
                          .dstOffsets = {{0, 0, 0}, {(int32_t)s->width, (int32_t)s->height, 1}}};
        rec_CmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
        vk_full_barrier(cb);
        st.rt_dirty = true;
        album_held = true;
        return;
    }
}

// (device.c, between frames) writes the picture kept at the shutter; false: none was
bool renderer_save_album(const char *path) {
    if (!album_held) return false;
    renderer_save_texture_tex(&album_img, path);
    album_let_go();
    return true;
}

// The world camera for the menu's thread, which draws the beacons' columns after the frame was presented, when fg already
// belongs to the next one: kept when a candidate becomes the frame's most used.
static struct { pthread_mutex_t lock; float m[FG_CAMERA_FLOATS]; uint64_t frame; bool have; } world_vp = {.lock = PTHREAD_MUTEX_INITIALIZER};
static void world_vp_note(int i) {
    static int noted = -1;
    static uint64_t frame = ~0ull;
    if (frame == fg.frame_id && (noted == i || fg.cand[i].draws <= fg.cand[noted].draws)) return;
    frame = fg.frame_id, noted = i;
    pthread_mutex_lock(&world_vp.lock);
    memcpy(world_vp.m, fg.cand[i].m, sizeof world_vp.m);
    world_vp.frame = frame, world_vp.have = true;
    pthread_mutex_unlock(&world_vp.lock);
}
static bool fg_hud_draw(void) { return fg.hud_on && st.rt.ncolor && st.rt.color[0] == fg.out_rt; }

static void fg_draw(Prog *pr, CmdRec *r) {
    if (!g_fg_want && !dlss_wanted() && !rt_xess() && !g_settings.finer_ao && !g_settings.volumetric_fog &&
        g_settings.map_pins != 2 && !outlines_on() && g_settings.screen_filter != FILTER_GLASSES) return;  // (DLSS's and XeSS's camera vectors: dlss_scene and
                                                             //  fsr3_scene's XeSS branch make them the same way)
    uint64_t fnow = renderer_present_count();
    if (fg.frame_id != fnow) {
        fg.frame_id = fnow;
        fg.ncand = 0;
        fg.hudless_ok = fg.copy_pending = fg.hud_clear = fg.hud_on = false;
        fg.out_rt = fg.scene = NULL;
    }
    {   // (testing) SAVAGEWIND_FG_HUD_DRAWS=<n> (counted as SAVAGEWIND_FG_SHOT_AT): from there, one frame's draws over the
        // HUD-less copy's image (the HUD's), with their blend, as [fg] HUD draw lines
        extern uint64_t framepace_script_now(void);
        static long at = -1;
        static uint64_t on;
        if (at < 0) at = getenv("SAVAGEWIND_FG_HUD_DRAWS") ? atol(getenv("SAVAGEWIND_FG_HUD_DRAWS")) : 0;
        uint64_t t = framepace_script_now() ? framepace_script_now() : fnow;
        if (at && (long)t >= at) on = fnow, at = 0;
        if (on && on == fnow && fg.hudless_ok && st.rt.ncolor && st.rt.color[0] == fg.out_rt)
            LOG("[fg] HUD draw: fs %016llx, %d textures, blend %d: colour %d %d op %d, alpha %d %d op %d, write %x\n",
                (unsigned long long)g_cur_fs_hash, (int)pr->fi->ntex, (int)(st.color_state[0] & 1),
                blend_factor(st.blend[0][1]), blend_factor(st.blend[0][2]), blend_op(st.blend[0][5]),
                blend_factor(st.blend[0][3]), blend_factor(st.blend[0][4]), blend_op(st.blend[0][6]), st.channel_mask & 0xF);
    }
    if (st.rt.depth && vk_texture_scale_group(st.rt.depth) == RS_SCENE) {
        Range u = st.ubuf[0][0];
        const float *f = (const float *)(uintptr_t)u.addr;
        if (u.addr && u.size >= FG_CAMERA_FLOATS * 4 && f[40] == 0 && f[41] == 0 && f[42] == -1 && f[43] == 0 &&
            f[57] > 10001 && f[56] > 0) {
            int i = 0;
            while (i < fg.ncand && (fg.cand[i].depth != st.rt.depth || fg.cand[i].cb != u.addr)) i++;
            if (i == fg.ncand && i < 4) {
                fg.ncand++;
                fg.cand[i].depth = st.rt.depth, fg.cand[i].cb = u.addr, fg.cand[i].draws = 0;
                memcpy(fg.cand[i].m, f, sizeof fg.cand[i].m);
                // Link's position as this frame's camera saw it: when the game submitted the list (uking::act::PlayerInfo
                // +0x88, objects.c nvn_exec_link). Read here it was often the next frame's, the game having moved on.
                fg.cand[i].has_link = nvn_exec_link(fg.cand[i].link);
            }
            if (i < 4 && ++fg.cand[i].draws >= 4) world_vp_note(i);
        }
    }
    if (!g_fg_want) return;
    NvnTexture *t = scene_composite(pr, r);
    if (t) {
        fg.out_rt = st.rt.color[0];
        fg.scene = t;
        fg.copy_pending = true;  // (after this draw: fg_before_draw)
    }
}

static bool invert4(const double *m, double *o) {  // (row-major, Gauss-Jordan)
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 8; c++) a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r);
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1e-12) return false;
        for (int k = 0; k < 8; k++) { double t = a[c][k]; a[c][k] = a[p][k]; a[p][k] = t; }
        double d = a[c][c];
        for (int k = 0; k < 8; k++) a[c][k] /= d;
        for (int r = 0; r < 4; r++) {
            if (r == c) continue;
            double s = a[r][c];
            for (int k = 0; k < 8; k++) a[r][k] -= s * a[c][k];
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) o[r * 4 + c] = a[r][c + 4];
    return true;
}

static void mul4d(const double *a, const double *b, double *o) {  // (row-major)
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            o[r * 4 + c] = 0;
            for (int k = 0; k < 4; k++) o[r * 4 + c] += a[r * 4 + k] * b[k * 4 + c];
        }
}

// The camera's projection and view-projection (fg.cand[].m) without the sub-pixel offset the temporal upscalers and TAA
// give it (output_scale.c rt_persp_offset): it differs from frame to frame, and left in, the whole picture seemed to
// shake by up to a pixel in the camera's motion vectors and in the matrices DLSS gets. The projection's offset moves clip
// x and y by minus itself times w. A bigger one is the game's, and stays.
static void cam_jitter(const float *m, double jit[2]) {
    for (int i = 0; i < 2; i++) jit[i] = fabsf(m[28 + 4 * i + 2]) < 0.005f ? m[28 + 4 * i + 2] : 0;
}
static void cam_view_proj(const float *m, double vp[16]) {
    double jit[2];
    cam_jitter(m, jit);
    for (int i = 0; i < 16; i++) vp[i] = m[12 + i];
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 4; c++) vp[r * 4 + c] += jit[r] * vp[12 + c];
}

static TexBackend *mvec_vectors_img;  // (the per-object motion vectors: mvec_scene_view)
static uint64_t mvec_filled = ~0ull;

// The world camera among this frame's candidates (fg_draw): the one on a depth target of w x h that the most draws
// used, or -1
static int cam_best(uint32_t w, uint32_t h) {
    int best = -1;
    for (int i = 0; i < fg.ncand; i++) {
        TexBackend *d = vk_tex(fg.cand[i].depth, true);
        if (d->image && d->width == w && d->height == h && d->layers == 1 && d->samples == 1 &&
            (best < 0 || fg.cand[i].draws > fg.cand[best].draws))
            best = i;
    }
    return best;
}
static TexBackend *cam_depth(uint32_t w, uint32_t h) {  // that camera's depth image, or NULL
    int k = cam_best(w, h);
    return k >= 0 ? vk_tex(fg.cand[k].depth, true) : NULL;
}

static bool scene_camera_and_depth(uint32_t w, uint32_t h, TexBackend **out_db, float inv_proj[16], float *out_near,
                                   float *out_far) {
    int best = cam_best(w, h);
    if (best < 0) return false;
    TexBackend *db = vk_tex(fg.cand[best].depth, true);
    if (!db || !db->image || !(db->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || db->width != w || db->height != h) return false;
    const float *m = fg.cand[best].m;
    double proj[16], inv[16];
    for (int i = 0; i < 16; i++) proj[i] = m[28 + i];
    if (!invert4(proj, inv)) return false;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) inv_proj[c * 4 + r] = (float)inv[r * 4 + c];
    *out_db = db;
    *out_near = m[56];
    *out_far = m[57];
    return true;
}

static bool scene_camera_world(uint32_t w, uint32_t h, TexBackend **out_db, float inv_vp[16], float cam_pos[3], float out_vp[16]) {
    int best = cam_best(w, h);
    if (best < 0) return false;
    TexBackend *db = vk_tex(fg.cand[best].depth, true);
    if (!db || !db->image || !(db->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || db->width != w || db->height != h) return false;
    const float *m = fg.cand[best].m;
    double vp[16], inv[16];
    for (int i = 0; i < 16; i++) vp[i] = m[12 + i];
    if (!invert4(vp, inv)) return false;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) inv_vp[c * 4 + r] = (float)inv[r * 4 + c];
    if (out_vp) for (int i = 0; i < 16; i++) out_vp[i] = (float)vp[i];
    cam_pos[0] = m[47]; cam_pos[1] = m[51]; cam_pos[2] = m[55];
    *out_db = db;
    return true;
}

// The frame's world camera for the overlay (Cheats > More light beacons): row-major, clip = vp * (x, y, z, 1), y up.
// Between a frame's last draw and its present. False: no world drawn (the title, a load, a full-screen menu).
bool vk_world_view_proj(double vp[16]) {
    float m[FG_CAMERA_FLOATS];
    pthread_mutex_lock(&world_vp.lock);
    bool ok = world_vp.have && world_vp.frame + 3 >= renderer_present_count();
    memcpy(m, world_vp.m, sizeof m);
    pthread_mutex_unlock(&world_vp.lock);
    if (ok) cam_view_proj(m, vp);
    return ok;
}

// The depth image's rows: uv.y = (ndc.y * ysign + 1) / 2
static float fg_ysign(void) {
    static float ysign;
    if (!ysign) {
        const char *e = getenv("SAVAGEWIND_FG_YSIGN");  // (testing: the image rows' direction)
        ysign = e ? (float)atof(e) : renderer_origin_lower_left() ? 1.0f : -1.0f;
    }
    return ysign;
}

// The camera's motion vectors (fg_mv.frag) into mv (RG16F at db's size), for frame generation and DLSS (dlss_scene):
// each pixel of db, the world camera's depth, back to a point in the world with this frame's view-projection (m: a
// camera candidate's floats) and that point through prev_vp, the previous frame's (this one's at a cut): its uv then
// minus its uv now. link / prev_link: Link's position now and in the previous frame (link NULL: none, or a cut).
// false: this view-projection doesn't invert (nothing made).
static bool cam_motion(VkCommandBuffer cb, const float *m, const double *prev_vp, const float *link,
                       const float *prev_link, TexBackend *db, TexBackend *mv) {
    double vp[16], inv[16], mm[16], box[12] = {0}, step[3] = {0};
    cam_view_proj(m, vp);
    if (!invert4(vp, inv)) return false;
    mul4d(prev_vp, inv, mm);  // (this frame's NDC -> the previous one's clip space)
    box[3] = 1e30;            // (nothing in it)
    static int no_link = -1;  // (A/B) SAVAGEWIND_FG_NO_LINK=1: camera motion only
    if (no_link < 0) no_link = getenv("SAVAGEWIND_FG_NO_LINK") != NULL;
    // Link: the points in his box (1.4 m wide, his feet + 0.1 to 1.9 m) move as he does, not as still ones. The camera
    // orbits him: on screen he stays where he is, and the camera's vectors alone took him along with the world behind,
    // which the interpolation smeared. His limbs and what he holds are still the optical flow's.
    // Riding (a horse, the Master Cycle Zero) what he rides moves with him: the box takes it in, 4.6 m along the way he
    // goes, 1.6 m across and down to the ground. Each point moves by his step in the world and is seen by each frame's
    // camera from there. All of it had the vector of his middle on the screen: right with the cycle seen from the
    // side, but pointing at the camera its two ends move apart as the camera turns, and they left a ghost.
    // Gliding: the paraglider over his head goes with him, wider than he is (#1945). The box is as wide each way, as he
    // doesn't always face the way he goes (the wind), and nothing else is there in the air. On his shield, the box goes
    // 0.2 m lower, to take the shield in.
    // He stands still: a step of 0, the camera's vectors in the box and out of it, wherever it points.
    if (!no_link && link) {
        extern bool rt_link_mounted(void);
        extern int rt_link_gear(void);
        bool mounted = rt_link_mounted();
        int gear = mounted ? 0 : rt_link_gear();
        double d[3], len, half[3] = {0.7, 0.9, 0.7}, mid = 1.0, dir[2] = {0, 1};
        for (int i = 0; i < 3; i++) d[i] = (double)prev_link[i] - link[i];
        if (mounted) half[0] = 0.8, half[1] = 1.9, half[2] = 2.3, mid = 0;
        if (gear == 1) half[0] = half[2] = 1.2, half[1] = 1.45, mid = 1.35;
        if (gear == 2) half[1] = 1.0, mid = 0.9;
        if ((len = sqrt(d[0] * d[0] + d[2] * d[2])) > 1e-3) dir[0] = d[0] / len, dir[1] = d[2] / len;
        const double axis[3][3] = {{dir[1], 0, -dir[0]}, {0, 1, 0}, {dir[0], 0, dir[1]}};  // (across, up, along)
        for (int a = 0; a < 3; a++) {
            double r[4] = {0};  // (a point's place along the axis, from the box's middle, in half sizes)
            for (int i = 0; i < 3; i++) r[i] = axis[a][i] / half[a], r[3] -= r[i] * (link[i] + (i == 1 ? mid : 0));
            for (int c = 0; c < 4; c++) {
                double s = 0;
                for (int i = 0; i < 4; i++) s += r[i] * inv[i * 4 + c];
                box[a * 4 + c] = s;
            }
        }
        for (int i = 0; i < 3; i++) {
            const double *r = prev_vp + (i == 2 ? 12 : i * 4);  // (clip x, y, w)
            step[i] = r[0] * d[0] + r[1] * d[1] + r[2] * d[2];
        }
        static int lg = -1;
        static uint64_t k;
        if (lg < 0) lg = getenv("SAVAGEWIND_FG_LOG") != NULL;
        if (lg && k++ % 60 == 0)
            LOG("[fg] Link%s at %.2f %.2f %.2f, his step %.3f %.3f %.3f m\n",
                mounted ? " (riding)" : gear == 1 ? " (gliding)" : gear == 2 ? " (surfing)" : "", link[0], link[1], link[2], -d[0], -d[1], -d[2]);
    }
    static const VkComponentMapping id = {0};
    VkImageView dv = vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    float pc[32];
    for (int c = 0; c < 4; c++) {
        pc[c] = (float)mm[c], pc[4 + c] = (float)mm[4 + c], pc[8 + c] = (float)mm[12 + c];
        pc[12 + c] = (float)inv[12 + c];
    }
    for (int i = 0; i < 12; i++) pc[16 + i] = (float)box[i];
    for (int i = 0; i < 3; i++) pc[28 + i] = (float)step[i];
    static int debug = -1;  // (testing) SAVAGEWIND_FG_MV_DEBUG=1: the pixels taken as Link in the motion vector image
    if (debug < 0) debug = getenv("SAVAGEWIND_FG_MV_DEBUG") != NULL;
    pc[31] = fg_ysign() * (debug ? 3 : nvn_depth_mode() == 0 ? 2 : 1);
    post_pass_pc(cb, "fg_mv.frag", &dv, 1, mv, pc, sizeof pc, false);
    return true;
}

typedef struct { VkCommandBuffer cb; FgConfig cfg; FgFrame f; } FgJob;
static _Atomic int fg_failed;
static void fg_run(void *arg) {
    FgJob *j = arg;
    if (!fg_dispatch(j->cb, &j->cfg, &j->f)) atomic_store(&fg_failed, 1);
}

// Camera motion vectors dlss_scene made this frame, which vk_fg_generate uses again when its depth, camera and Link
// match (#1062: one camera motion pass a frame with DLSS and frame generation both on, not two)
static struct {
    uint64_t frame;
    TexBackend *db, *mv;
    double prev_vp[16];
    bool has_prev_link;
    float prev_link[3];
} cam_mv_cache = {.frame = ~0ull};

extern bool vk_hdr_pq_pass(VkCommandBuffer cb, VkImageView src, VkImageView dst, uint32_t w, uint32_t h, bool decode);  // (device.c)

// At the game's present (device.c), outside the window image's rendering: the frames between the previous one and
// t (b: its image) into gens[], in order; how many (DLSS: Video > Frame generation multiplier - 1, FSR 3: 1), or 0
// (not wanted, or this frame lacks what it needs: the next one starts over).
int vk_fg_generate(NvnTexture *t, TexBackend *b, TexBackend **gens) {
    // (the game composites the scene into an image of its own and copies that into the presented one: the same size)
    TexBackend *ob = fg.out_rt ? vk_tex(fg.out_rt, true) : NULL;
    bool same = ob && ob->width == b->width && ob->height == b->height && fg.present_format == unorm_of(b->format);
    fg.present_format = unorm_of(b->format);
    if (fg.copy_pending) fg_copy_hudless();  // (nothing drawn after the composite)
    {   // (the backend changed: the other one's contexts and images freed. DLSS's feature holds ~0.5 GB at 4K)
        static int last;
        int now_b = g_fg_want ? g_fg_want : last;  // (not over the menus: kept for when play goes on)
        if (g_settings.frame_gen == FG_OFF && !getenv("SAVAGEWIND_FG")) now_b = FG_OFF;
        if (now_b != last && (last == FG_FSR3 || (last == FG_DLSS && vk_dlssg_live()))) {
            vk_wait_idle_for_contexts();
            if (last == FG_FSR3) fg_destroy();
            else vk_dlssg_release();
            LOG("[fg] %s frame generation freed\n", last == FG_FSR3 ? "AMD FSR 3" : "NVIDIA DLSS");
        }
        last = now_b;
    }
    uint64_t now = SDL_GetTicksNS();
    float frame_ms = fg.last_ns ? (float)((now - fg.last_ns) / 1e6) : 16.7f;
    fg.last_ns = now;
    int ngen = 0;
    TexBackend *scene = fg.scene && same ? vk_tex(fg.scene, true) : NULL;
    int best = scene ? cam_best(scene->width, scene->height) : -1;
    bool ok = g_fg_want && fg.hudless_ok && best >= 0 && b->image && b->layers == 1 && b->samples == 1;
    {   // why not, now and then (a frame in play without what generation needs)
        static uint64_t n;
        if (g_fg_want && !ok && n++ % 300 == 0)
            LOG("[fg] frame not generated: HUD-less image %d (composite into an image of the presented one's size %d), scene %s, %d camera "
                "candidates%s\n", fg.hudless_ok, same, scene ? "found" : "missing", fg.ncand,
                best < 0 && fg.ncand ? " (none on a depth target of the scene's size)" : "");
    }
    if (ok) {
        const float *m = fg.cand[best].m;
        double vp[16];
        cam_view_proj(m, vp);
        float pos[3] = {m[47], m[51], m[55]}, right[3] = {m[44], m[48], m[52]}, up[3] = {m[45], m[49], m[53]};
        float fwd[3] = {-m[46], -m[50], -m[54]};
        float dp = 0, dot = 0;
        for (int k = 0; k < 3; k++) dp += (pos[k] - fg.prev_pos[k]) * (pos[k] - fg.prev_pos[k]), dot += fwd[k] * fg.prev_fwd[k];
        // a cut: no history (a jump of over 10 m, or the view turned over ~35 degrees in a frame)
        bool reset = !fg.have_prev || dp > 100 || dot < 0.82f;
        {
            static int lg = -1;
            static uint64_t k;
            if (lg < 0) lg = getenv("SAVAGEWIND_FG_LOG") != NULL;
            if (lg && k++ % 60 < 4)
                LOG("[fg] camera %d of %d (%d draws) at %.1f %.1f %.1f, moved %.2f m, turn %.4f%s\n", best, fg.ncand,
                    fg.cand[best].draws, pos[0], pos[1], pos[2], sqrtf(dp), dot, reset ? ", reset" : "");
        }
        if (reset) memcpy(fg.prev_vp, vp, sizeof vp);
        TexBackend *db = vk_tex(fg.cand[best].depth, true);
        vk_end_pass();
        VkCommandBuffer cb = vk_cmd();
        TexBackend *mv = NULL;
        bool link = fg.cand[best].has_link && !reset && fg.have_prev_link;
        // The scene's per-object motion vectors (mvec.c: everything that moves, jitter taken out) when they were made
        // this frame, at the depth's size, with SAVAGEWIND_FG_OBJECT_VECTORS=1: in place of the camera's and Link's box.
        // Their .xy are clip-space NDC differences (y up, the image's y down), FSR's uv offset over the render size
        // (-x / 2, y / 2), as for the FSR 3 upscaler (fsr3_scene).
        bool objv = mvec_filled == renderer_present_count() && mvec_vectors_img && mvec_vectors_img->width == db->width &&
                    mvec_vectors_img->height == db->height && g_fg_want != FG_DLSS;  // (DLSS: the camera's)
        if (!mvec_for_framegen()) objv = false;  // (the default: they break up foliage, mvec.c mvec_for_framegen)
        if (objv) mv = mvec_vectors_img, ok = true;
        else if (!reset && cam_mv_cache.frame == renderer_present_count() && cam_mv_cache.db == db && cam_mv_cache.mv &&
                 memcmp(cam_mv_cache.prev_vp, fg.prev_vp, sizeof fg.prev_vp) == 0 && cam_mv_cache.has_prev_link == link &&
                 (!link || memcmp(cam_mv_cache.prev_link, fg.prev_link, sizeof fg.prev_link) == 0)) {
            mv = cam_mv_cache.mv;
            ok = true;
        } else {
            mv = fg_image(1, db->width, db->height, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
            gp_mark(cb, "frame generation: motion vectors");
            ok = cam_motion(cb, m, fg.prev_vp, link ? fg.cand[best].link : NULL, fg.prev_link, db, mv);
        }
        if (ok) {
            TexBackend *hl = fg_image(0, b->width, b->height, srgb_of(unorm_of(b->format)), VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
            bool dump = false;
            {   // (testing) SAVAGEWIND_FG_INPUTS_AT=<n> (counted as SAVAGEWIND_FG_SHOT_AT): the first generated frame
                // from there, its HUD-less image, motion vectors and final image, once
                extern uint64_t framepace_script_frame(uint64_t presented);
                static long at = -1;
                if (at < 0) at = getenv("SAVAGEWIND_FG_INPUTS_AT") ? atol(getenv("SAVAGEWIND_FG_INPUTS_AT")) : 0;
                if (at && (long)framepace_script_frame(renderer_present_count() + 1) >= at) {
                    at = 0, dump = true;
                    SDL_CreateDirectory("build/frames");
                    save_view_png(hl, raw_view(hl), "build/frames/fg_hudless.png");
                    save_view_png(mv, post_view(mv), "build/frames/fg_motion.png");
                    save_view_png(b, raw_view(b), "build/frames/fg_color.png");
                    cb = vk_cmd();
                }
            }
            // HDR (b is the game's float picture, device.c present_locked): FSR 3 and DLSS-G get it and the HUD-less
            // copy in PQ, A2B10G10R10, as HDR10 carries them; what they make is in PQ too, back to float below
            bool pq = b->format == VK_FORMAT_R16G16B16A16_SFLOAT;
            VkFormat io = pq ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : unorm_of(b->format);
            TexBackend *in_c = b, *in_h = hl;
            float peak = 0, gw, uw;
            if (pq) {
                in_c = fg_image(7, b->width, b->height, io, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
                in_h = fg_image(8, hl->width, hl->height, io, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
                vk_hdr_nits(&peak, &gw, &uw);
                vk_full_barrier(cb);
                ok = vk_hdr_pq_pass(cb, raw_view(b), raw_view(in_c), b->width, b->height, false) &&
                     vk_hdr_pq_pass(cb, raw_view(hl), raw_view(in_h), hl->width, hl->height, false);
                vk_full_barrier(cb);
                static int told;
                if (!told++) LOG("[fg] frame generation in PQ (A2B10G10R10), its frames back to the float picture\n");
            }
            bool dlss = g_fg_want == FG_DLSS;
            int n = dlss ? frame_gen_mult(FG_DLSS) - 1 : 1;
            TexBackend *outs[3];
            for (int k = 0; k < n; k++)
                outs[k] = fg_image(2 + k, b->width, b->height, io,
                                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            TexBackend *o = outs[0];
            // Mirrored world: the final and HUD-less images are flipped (scene_post, after the upscalers), the scene's
            // depth, the motion vectors and the camera aren't. Generation runs on copies of the two flipped back (fg
            // images 5 and 6, a mirrored blit each), all of it as the game made it, and what it makes is flipped after
            // (mirrored): no motion vector or matrix changes. A format the GPU can't blit: generated as it was.
            TexBackend *color = in_c, *hudless = in_h;
            bool mirrored = false, hud_back = false;  // (hud_back: DLSS made the frames without the HUD)
            TexBackend *ul = NULL;  // (DLSS: the HUD's layer)
            const float srgb[8] = {pq ? 0.0f : 1.0f, fg.hud_on ? 1.0f : 0.0f};  // (the game's images: sRGB without HDR, else linear)
            if (rt_mirror()) {
                TexBackend *uc = fg_image(5, in_c->width, in_c->height, in_c->format, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
                TexBackend *uh = fg_image(6, in_h->width, in_h->height, in_h->format, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
                if (mirror_blit_ok(in_c) && mirror_blit_ok(uc) && mirror_blit_ok(in_h) && mirror_blit_ok(uh)) {
                    gp_mark(cb, "frame generation: mirrored world, inputs unflipped");
                    mirror_blit(cb, in_c, uc);
                    mirror_blit(cb, in_h, uh);
                    color = uc, hudless = uh, mirrored = true;
                }
            }
            FgConfig cfg = {b->width, b->height, db->width, db->height, unorm_of(color->format), unorm_of(hudless->format), false};
            static int dbg = -1;
            if (dbg < 0) dbg = getenv("SAVAGEWIND_FG_DEBUG_VIEW") != NULL;
            FgFrame f = {.color = {color->image, unorm_of(color->format), color->width, color->height},
                         .hudless = {hudless->image, unorm_of(hudless->format), hudless->width, hudless->height},
                         .depth = {db->image, db->format, db->width, db->height},
                         .motion = {mv->image, mv->format, mv->width, mv->height},
                         .out = {o->image, o->format, o->width, o->height},
                         .near_ = m[56], .far_ = m[57], .fovy = 2 * atanf(1 / m[33]), .frame_ms = frame_ms,
                         .frame_id = ++fg.frame_id, .reset = reset, .debug_view = dbg, .max_nits = pq ? peak : 0};
            if (objv) f.motion_scale[0] = -0.5f * (float)db->width, f.motion_scale[1] = 0.5f * (float)db->height;
            {
                static int lo = -1;
                if (lo != (int)objv) LOG("[fg] motion vectors: %s\n", objv ? "per object (mvec)" : "camera and Link's box");
                lo = objv;
            }
            memcpy(f.cam_pos, pos, sizeof pos), memcpy(f.cam_up, up, sizeof up);
            memcpy(f.cam_right, right, sizeof right), memcpy(f.cam_fwd, fwd, sizeof fwd);
            if (!g_fg_vk.dev) g_fg_vk = (FgVk){g_vk.phys, g_vk.dev, vk_wait_idle_for_contexts};
            vk_full_barrier(cb);
            gp_mark(cb, dlss ? "frame generation: DLSS" : "frame generation: FSR 3 optical flow + interpolation");
            static int test = -1;  // (measuring) SAVAGEWIND_FG_TEST=2: no interpolation (the HUD-less copy shown instead)
            if (test < 0) test = getenv("SAVAGEWIND_FG_TEST") ? atoi(getenv("SAVAGEWIND_FG_TEST")) : 0;
            if (!ok) {
                // (HDR: the PQ passes unavailable: no frame made this time)
            } else if (test == 2) {
                outs[0] = hl, n = 1;
                ok = true;
                mirrored = false;  // (hl itself, flipped already)
            } else if (dlss) {
                // NVIDIA DLSS Frame Generation (dlss.c): the same inputs, and the camera's matrices. NGX records into cb
                // on the recorder thread, in its turn, as FidelityFX does below (dlss.c dlssg_run)
                // The HUD kept out of generation: NGX gets the HUD-less image as its frame too, and each frame it makes
                // gets the HUD back over it at the end (hud_back: fg_ui_layer.frag, fg_ui_over.frag), from the game's own
                // final and HUD-less images. Handed to NGX (DLSSG.UIAlpha) the opacity left blocks around
                // the HUD's soft shadows, and a mask smears under them. The HUD is the newer real frame's.
                // (A/B) SAVAGEWIND_DLSSG_UI_IN=1: NGX gets the final image and the opacity instead;
                // SAVAGEWIND_DLSSG_NO_UI_ALPHA=1, with it: no opacity either
                TexBackend *ua = NULL;
                static int ui_in = -1, no_ua;
                if (ui_in < 0) {
                    ui_in = getenv("SAVAGEWIND_DLSSG_UI_IN") != NULL;
                    no_ua = getenv("SAVAGEWIND_DLSSG_NO_UI_ALPHA") != NULL;
                }
                if (!ui_in || !no_ua) {
                    ul = fg_image(13, b->width, b->height, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
                    VkImageView lv[3] = {raw_view(b), raw_view(hl), raw_view(ob)};
                    gp_mark(cb, "frame generation: DLSS, the HUD's layer");
                    post_pass(cb, "fg_ui_layer.frag", lv, 3, ul, srgb, false);
                    vk_full_barrier(cb);
                }
                if (ui_in && !no_ua) {
                    VkImageView uv[1] = {raw_view(ul)};
                    const float flip[8] = {mirrored ? 1.0f : 0.0f};
                    ua = fg_image(12, color->width, color->height, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
                    post_pass(cb, "fg_ui_alpha.frag", uv, 1, ua, flip, false);
                    vk_full_barrier(cb);
                    if (dump) save_view_png(ua, post_view(ua), "build/frames/fg_ui_alpha.png"), cb = vk_cmd();
                }
                gp_mark(cb, "frame generation: DLSS");  // (its own time again, after the passes above)
                static int told;
                if (!told++) LOG("[fg] DLSS frame generation: %s, its opacity %s\n", ui_in ? "NGX gets the HUD" : "the HUD kept out, put back over the frames made",
                                 fg.hud_on ? "from its draws" : "estimated");
                DlssgFrame d = {.color = ui_in ? color : hudless, .hudless = hudless, .view_format = unorm_of(color->format), .depth = db, .motion = mv,
                                .out = {outs[0], outs[n > 1 ? 1 : 0], outs[n > 2 ? 2 : 0]}, .count = n,
                                .ui_alpha = ui_in ? ua : NULL,
                                .ysign = fg_ysign(), .gl_depth = nvn_depth_mode() == 0, .near_ = f.near_, .far_ = f.far_, .fovy = f.fovy,
                                .reset = reset};
                memcpy(d.vp, vp, sizeof vp), memcpy(d.prev_vp, fg.prev_vp, sizeof d.prev_vp);
                for (int i = 0; i < 16; i++) d.proj[i] = m[28 + i];
                double jit[2];
                cam_jitter(m, jit);
                d.proj[2] -= jit[0], d.proj[6] -= jit[1];
                memcpy(d.cam_pos, pos, sizeof pos), memcpy(d.cam_up, up, sizeof up);
                memcpy(d.cam_right, right, sizeof right), memcpy(d.cam_fwd, fwd, sizeof fwd);
                ok = vk_dlssg_dispatch(cb, &d);
                hud_back = ok && !ui_in;
            } else if (atomic_load(&fg_failed)) {
                ok = false;
            } else {
                // FidelityFX records into cb itself, and may wait for the device: the recorder thread makes the call,
                // in its turn (fg_run; with the recorder off, here and now), as fsr3_scene does.
                static FgJob jobs[8];
                static unsigned nj;
                FgJob *j = &jobs[nj++ & 7];
                *j = (FgJob){cb, cfg, f};
                rec_custom(fg_run, j);
                ok = true;
            }
            vk_full_barrier(cb);
            if (ok && mirrored) {  // (in place, through post image 40: the frames generated unflipped, as presented)
                gp_mark(cb, "frame generation: mirrored world, outputs flipped");
                for (int k = 0; k < n; k++) map_mirror_image(outs[k], 40);
                cb = vk_cmd();
            }
            if (ok && pq && test != 2) {  // (the frames made, in PQ, back to float: presented as the game's are)
                vk_full_barrier(cb);
                for (int k = 0; k < n && ok; k++) {
                    TexBackend *fl = fg_image(9 + k, outs[k]->width, outs[k]->height, VK_FORMAT_R16G16B16A16_SFLOAT,
                                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
                    ok = vk_hdr_pq_pass(cb, raw_view(outs[k]), raw_view(fl), fl->width, fl->height, true);
                    outs[k] = fl;
                }
                vk_full_barrier(cb);
            }
            if (ok && hud_back) {  // (DLSS: the HUD back over each frame made, from the game's own final and HUD-less
                                   //  images, as presented: linear with HDR, the frames back in float; into images of
                                   //  their own)
                vk_full_barrier(cb);
                gp_mark(cb, "frame generation: DLSS, the HUD put back");
                for (int k = 0; k < n; k++) {
                    TexBackend *w = fg_image(14 + k, outs[k]->width, outs[k]->height, outs[k]->format,
                                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
                    VkImageView ov[2] = {raw_view(outs[k]), raw_view(ul)};
                    post_pass(cb, "fg_ui_over.frag", ov, 2, w, srgb, false);
                    outs[k] = w;
                }
                vk_full_barrier(cb);
            }
            gp_mark(cb, "frame generation: done");
            vk_dyn_forget();
            if (ok) {
                ngen = n;
                for (int k = 0; k < n; k++) gens[k] = outs[k];
            }
            static int logged;
            if (!logged++)
                LOG("[fg] first frame: depth %ux%u format %d, final image %ux%u format %d, near %g far %g fovy %.1f\n",
                    db->width, db->height, db->format, b->width, b->height, b->format, m[56], m[57], f.fovy * 57.29578f);
        }
        memcpy(fg.prev_vp, vp, sizeof vp);
        memcpy(fg.prev_pos, pos, sizeof pos), memcpy(fg.prev_fwd, fwd, sizeof fwd);
        fg.have_prev_link = fg.cand[best].has_link;
        memcpy(fg.prev_link, fg.cand[best].link, sizeof fg.prev_link);
    }
    fg.have_prev = ok;
    fg.ncand = 0;
    fg.hudless_ok = fg.copy_pending = fg.hud_clear = fg.hud_on = false;
    fg.out_rt = fg.scene = NULL;
    return ngen;
}

// ================================================================== DLSS (Video > Upscaler; dlss.c)
// NVIDIA DLSS Super Resolution at the scene -> final image composite (scene_post): the 3D scene, at its internal
// resolution (RS_SCENE), to its size in the final image before the HUD is drawn over it. Besides the colour it takes
// the world camera's depth and the camera's motion vectors, the ones frame generation makes (fg_draw finds the camera,
// cam_motion makes the vectors, Link's box included), so it keeps its history from frame to frame. The history is
// reset at a cut (as frame generation's: a jump of over 10 m or a turn of over ~35 degrees), after a frame without
// DLSS, and with no world camera (the title screen: the scene's own depth then, and no motion). The world camera is
// jittered (output_scale.c rt_persp_offset: Halton, 8 x the upscale's area phases, as NVIDIA's guide has it) and the
// textures' LOD biased (scene_mip_bias), so the history adds detail beyond the render size. The motion vectors are
// the scene's per-object ones (mvec.c, as FSR 3's: fsr3_scene) when they were made this frame at the scene's size,
// else the camera's. SAVAGEWIND_DLSS_HISTORY=0: the history reset every frame (A/B); SAVAGEWIND_DLSS_VECTORS=camera:
// (A/B) the camera's vectors always; SAVAGEWIND_DLSS_JITTER_AT=<frame>:<pp|nn|np|pn|off>,...: (testing) the jitter's
// signs as NGX gets them (pp: FSR 3's, the default) from that presented frame on, the camera's jitter unchanged
// (same-view A/B in one run); SAVAGEWIND_DLSS_LOG=1: the camera now and then.
static struct {
    double prev_vp[16];
    float prev_pos[3], prev_fwd[3], prev_link[3];
    bool have_prev, have_prev_link;
    uint64_t frame;  // (renderer_present_count() of the last frame DLSS ran in)
} dl;

static bool dlss_wanted(void) { return g_settings.upscaler == UPSCALE_DLSS && vk_dlss_available(); }

// color (the scene, graded or not) to ow x oh: DLSS's output (post image 9), or NULL (no depth of the scene's size, or
// NGX failed: FSR 1 for this frame; FSR 1 from then on when NGX can't make DLSS at all). XeSS (UPSCALE_XESS) shares
// this camera-vector path: its xess_scene (below) hands the same images to libxess.dll.
static TexBackend *dlss_scene(VkCommandBuffer cb, TexBackend *color, uint32_t ow, uint32_t oh) {
    const VkFormat of = VK_FORMAT_R16G16B16A16_SFLOAT;  // (NGX writes a storage image, whatever the scene's format)
    static int of_storage = -1;  // (asked once: the device doesn't change)
    if (of_storage < 0) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, of, &fp);
        of_storage = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    }
    if (!of_storage) return NULL;
    int best = cam_best(color->width, color->height);
    TexBackend *db = best >= 0 ? vk_tex(fg.cand[best].depth, true) : scene_depth ? vk_tex(scene_depth, true) : NULL;
    if (best < 0 && (!db || db->width != color->width || db->height != color->height))
        for (int j = 0; j < 4; j++)  // (no world camera this frame: the scene's own depth of its size, drawn this frame)
            if (scene_depths[j].t && scene_depths[j].frame == renderer_present_count() &&
                scene_depths[j].w == color->width && scene_depths[j].h == color->height) {
                db = vk_tex(scene_depths[j].t, true);
                break;
            }
    if (!db || !db->image || !(db->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || db->width != color->width ||
        db->height != color->height) {
        static int warned;
        if (warned++ < 8) LOG("[dlss] no depth of the scene's size (%ux%u): FSR 1 for this frame\n", color->width, color->height);
        dl.have_prev = false;
        return NULL;
    }
    static int history = -1, lg = -1;
    if (history < 0) history = getenv("SAVAGEWIND_DLSS_HISTORY") ? atoi(getenv("SAVAGEWIND_DLSS_HISTORY")) : 1;
    if (lg < 0) lg = getenv("SAVAGEWIND_DLSS_LOG") != NULL;
    uint64_t frame = renderer_present_count();
    static int camv = -1;
    if (camv < 0) camv = getenv("SAVAGEWIND_DLSS_VECTORS") && !strcmp(getenv("SAVAGEWIND_DLSS_VECTORS"), "camera");
    // (the object vectors, with their own depth: clip-space NDC differences, FSR's scale; fsr3_scene)
    TexBackend *ov = mvec_vectors_img, *od = mvec_depth ? vk_tex(mvec_depth, false) : NULL;
    float jit[2] = {0, 0}, nr, fr, fov;
    bool objv = !camv && mvec_filled == frame && ov && ov->width == color->width && ov->height == color->height && od &&
                od->image && (od->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && od->width == color->width &&
                od->height == color->height;
    bool jittered = mvec_camera_now(jit, &nr, &fr, &fov) && rt_jitter_on();
    if (!jittered) jit[0] = jit[1] = 0;
    if (objv) db = od;
    TexBackend *mv = post_image_ex(35, db->width, db->height, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    bool reset = true, moved = false;
    if (best >= 0) {
        const float *m = fg.cand[best].m;
        double vp[16];
        cam_view_proj(m, vp);
        float pos[3] = {m[47], m[51], m[55]}, fwd[3] = {-m[46], -m[50], -m[54]};
        float dp = 0, dot = 0;
        for (int k = 0; k < 3; k++) dp += (pos[k] - dl.prev_pos[k]) * (pos[k] - dl.prev_pos[k]), dot += fwd[k] * dl.prev_fwd[k];
        reset = !history || !dl.have_prev || dl.frame + 1 != frame || dp > 100 || dot < 0.82f;
        if (reset) memcpy(dl.prev_vp, vp, sizeof vp);
        bool link = fg.cand[best].has_link && !reset && dl.have_prev_link;
        if (objv) mv = ov, moved = true;
        else {
            gp_mark(cb, "DLSS: motion vectors");
            moved = cam_motion(cb, m, dl.prev_vp, link ? fg.cand[best].link : NULL, dl.prev_link, db, mv);
            if (moved && !reset) {
                cam_mv_cache.frame = frame;
                cam_mv_cache.db = db;
                cam_mv_cache.mv = mv;
                memcpy(cam_mv_cache.prev_vp, dl.prev_vp, sizeof cam_mv_cache.prev_vp);
                cam_mv_cache.has_prev_link = link;
                if (link) memcpy(cam_mv_cache.prev_link, dl.prev_link, sizeof cam_mv_cache.prev_link);
            }
        }
        static uint64_t k;
        if (lg && k++ % 60 < 4)
            LOG("[dlss] camera %d of %d (%d draws) at %.1f %.1f %.1f, moved %.2f m, turn %.4f%s%s%s\n", best, fg.ncand,
                fg.cand[best].draws, pos[0], pos[1], pos[2], sqrtf(dp), dot, reset ? ", reset" : "",
                moved ? "" : ", no motion vectors", objv ? ", object vectors" : "");
        memcpy(dl.prev_vp, vp, sizeof vp);
        memcpy(dl.prev_pos, pos, sizeof pos), memcpy(dl.prev_fwd, fwd, sizeof fwd);
        dl.have_prev_link = fg.cand[best].has_link;
        memcpy(dl.prev_link, fg.cand[best].link, sizeof dl.prev_link);
    }
    if (!moved) {  // (zero vectors: no temporal data, the history starts over)
        vk_full_barrier(cb);
        VkClearColorValue zero = {{0, 0, 0, 0}};
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        rec_CmdClearColorImage(cb, mv->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        reset = true;
    }
    dl.have_prev = moved;
    dl.frame = frame;
    // DLSS's Bias Current Color mask: FSR 3's reactive mask, from the object vectors' .z (the blended effects: the night
    // mist, fog, particles), which without it trailed and smeared in DLSS's history while FSR 3 and XeSS kept them
    // (#1030). Post image 15, FSR 3's own (one upscaler runs a frame). SAVAGEWIND_DLSS_REACTIVE=0: (testing) without it.
    TexBackend *bias = NULL;
    static int reactive = -1;
    if (reactive < 0) reactive = !getenv("SAVAGEWIND_DLSS_REACTIVE") || atoi(getenv("SAVAGEWIND_DLSS_REACTIVE")) != 0;
    if (objv && reactive) {
        bias = post_image(15, color->width, color->height, VK_FORMAT_R8_UNORM);
        VkImageView ri[3] = {post_view(ov)};
        float rpc[8] = {1.0f};
        gp_mark(cb, "DLSS: reactive mask");
        post_pass(cb, "fsr3_reactive.frag", ri, 1, bias, rpc, false);
    }
    TexBackend *o = post_image_ex(34, ow, oh, of, VK_IMAGE_USAGE_STORAGE_BIT);  // (NGX writes it as a storage image)
    vk_full_barrier(cb);
    gp_mark(cb, "DLSS: %ux%u -> %ux%u", color->width, color->height, ow, oh);
    uint32_t w = color->width, h = color->height;
    float flip = nvn_window_origin() == 0 ? -1.0f : 1.0f;  // (the game's NDC y to clip y, as fsr3_scene's)
    float sx = objv ? -0.5f * (float)w : (float)mv->width, sy = objv ? 0.5f * (float)h : (float)mv->height;
    float jx = jit[0] * (float)w * 0.5f, jy = -jit[1] * flip * (float)h * 0.5f;
    {
        static int n = -1;
        static unsigned long long at[8];
        static char mode[8][4];
        if (n < 0) {
            n = 0;
            for (const char *e = getenv("SAVAGEWIND_DLSS_JITTER_AT"); e && *e && n < 8;) {
                if (sscanf(e, "%llu:%3[^,]", &at[n], mode[n]) != 2) break;
                n++;
                e = strchr(e, ',');
                if (e) e++;
            }
        }
        const char *md = NULL;
        for (int i = 0; i < n; i++)
            if (frame >= at[i]) md = mode[i];
        if (md && !strcmp(md, "off")) jx = jy = 0;
        else if (md && strlen(md) == 2) jx *= md[0] == 'n' ? -1 : 1, jy *= md[1] == 'n' ? -1 : 1;
    }
    ck_mark(cb, "DLSS", color->width, color->height, 0, 0, 0, 0);  // (a loss in NGX's own work: its mark begun, the next not)
    bool ok = vk_dlss_apply(cb, color, db, mv, bias, o, (unsigned)upscale_quality_now(), jx, jy, sx, sy, reset);
    ck_mark(cb, "after DLSS", color->width, color->height, 0, 0, 0, 0);
    // (the next frames' jitter sequence: 8 x the upscale's area, NVIDIA's recommended length)
    float area = (float)ow * (float)oh / ((float)w * (float)h);
    rt_jitter_set_phases((uint32_t)ceilf(8.0f * (area > 1 ? area : 1)));
    vk_dyn_forget();
    if (!ok) {
        dl.have_prev = false;
        if (!vk_dlss_available()) {
            LOG("[dlss] NGX can't run DLSS here: FSR 1 instead\n");
            g_settings.upscaler = UPSCALE_FSR1;
        }
        return NULL;
    }
    static int logged;
    if (!logged++)
        LOG("[dlss] first frame: %ux%u (format %d) -> %ux%u, depth format %d, %s, %s\n", color->width, color->height,
            color->format, ow, oh, db->format, objv ? "object motion vectors" : best >= 0 ? "camera motion vectors" : "no world camera",
            jittered ? "jittered" : "no jitter");
    return o;
}

// (mvec.c) At the scene composite (scene_post's detection: the draw that puts the 3D scene, t, into the final image),
// once a frame: the motion vectors of the frame (post image 10, the motion target's size): the object vectors where a
// draw wrote one, the camera's motion elsewhere (shaders.c mvec_fill.frag, mvec_reprojection). SAVAGEWIND_MVEC_VIEW:
// then drawn over the scene (mvec_view.frag) into an image the composite samples instead of it (scene_up). With
// Video > Anti-aliasing TAA, mvec_taa's output for the scene t in *taa_t / *taa (scene_post goes on from it).
static TexBackend *mvec_taa(VkCommandBuffer cb, TexBackend *b, uint64_t frame);
static TexBackend *taa_img;  // (this frame's TAA output, of the scene taa_tex)
static NvnTexture *taa_tex;
static bool mvec_scene_view(Prog *pr, CmdRec *r, NvnTexture **taa_t, TexBackend **taa) {
    if (g_cur_fs_hash == 0xd4fa32dabc35066cull) return false;
    NvnTexture *rt = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (!mvec_target_img || !rt || r->x[2] > 6 || !pr->fi->ntex || vk_texture_scale_group(rt) != RS_OUT) return false;
    const float *vp = st.viewport[0];
    if (vp[2] < rt->width * 0.5f || vp[3] < rt->height * 0.5f) return false;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        if (!t || t->target != 1 || vk_texture_scale_group(t) != RS_SCENE || t->width * 2 < vp[2] || t->height * 2 < vp[3]) continue;
        TexBackend *b = vk_tex(t, false);
        if (!b->image || b->layers != 1 || b->samples != 1 || b->depth != 1 || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) continue;
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, b->format, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) continue;
        uint64_t frame = renderer_present_count();
        float m[16];
        TexBackend *db = mvec_depth ? vk_tex(mvec_depth, false) : NULL;
        float jit[2];
        if (mvec_filled != frame && db && db->image && db->width == mvec_target_img->width &&
            db->height == mvec_target_img->height && mvec_reprojection(m, jit)) {
            mvec_filled = frame;
            vk_end_pass();
            VkCommandBuffer cb = vk_cmd();
            static const VkComponentMapping id = {0};
            VkImageView dv = vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
            mvec_vectors_img = post_image(10, mvec_target_img->width, mvec_target_img->height, mvec_target_img->format);
            float pc[24] = {0};
            memcpy(pc, m, sizeof m);
            pc[16] = nvn_window_origin() == 0 ? -1.0f : 1.0f;
            pc[17] = nvn_depth_mode() == 0 ? 1.0f : 0.0f;
            pc[18] = (float)mvec_camera_only();
            pc[20] = jit[0], pc[21] = jit[1];
            VkImageView in[3] = {post_view(mvec_target_img), dv};
            post_pass_pc(cb, "mvec_fill.frag", in, 2, mvec_vectors_img, pc, sizeof pc, false);
            vk_full_barrier(cb);
            taa_img = NULL;
            if (rt_antialias() == AA_TAA && !rt_fsr3() && !rt_xess() && !dlss_wanted()) {  // (FSR 3, XeSS, DLSS: their own)
                bool ao = g_settings.finer_ao, fog = scene_fog_wanted();
                TexBackend *air = ao || fog ? scene_air(cb, b, vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT), ao, fog) : NULL;
                taa_img = mvec_taa(cb, air ? air : b, frame);
            }
            taa_tex = t;
        }
        if (mvec_filled == frame && taa_img && taa_tex == t) *taa = taa_img, *taa_t = t;  // (a second composite: the same)
        if (!mvec_view_enabled()) return false;
        TexBackend *vec = mvec_filled == frame && mvec_vectors_img ? mvec_vectors_img : mvec_target_img;
        vk_end_pass();
        VkCommandBuffer cb = vk_cmd();
        static const VkComponentMapping id = {0};
        VkImageView src = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
        TexBackend *o = post_image(9, b->width, b->height, b->format);
        float pc[8] = {mvec_view_enabled(), 0, 0, 0, (float)vec->width, (float)vec->height, (float)b->width, (float)b->height};
        VkImageView in[3] = {src, post_view(vec)};
        post_pass(cb, "mvec_view.frag", in, 2, o, pc, false);
        vk_full_barrier(cb);
        scene_up.t = t;
        scene_up.img = o;
        scene_up.sx = scene_up.sy = 1;
        return true;
    }
    return false;
}

// Temporal anti-aliasing (Video > Anti-aliasing TAA): the scene b (jittered: output_scale.c rt_persp_offset, Halton
// (2, 3) over 8 frames) accumulated over frames along this frame's motion vectors (just filled), with the scene depth:
// AMD FSR 3.1's upscaler's reconstruction at the scene's own size, as our compute passes (shaders.c taa_*.comp, which
// describes each). Post images, at the scene's size unless said:
//   16 nearest depth / vector per pixel (RGBA32F); 17 / 18 luma (this frame's and last frame's, in turn); 19 this
//   frame's nearest depths where they were last frame (R32 uint, cleared to +inf); 20-22 the shading change's
//   differences at half, quarter and eighth size, 23 the shading change (half size); 24 reactive, disocclusion,
//   shading change, accumulation (RGBA8); 25 / 26 the accumulation (in turn); 27 new thin-feature locks; 28 / 29 the
//   last 4 lumas (in turn); 30 luma instability; 11 / 12 the history (RGB, lock: in turn); 31 the output (RGB, the
//   scene's alpha), RGBA16F, which FSR 1 and CAS take from there.
// The history starts over when a frame was not blended (TAA off, a frame without the scene) or the size changed.
// NULL when the vectors or the depth aren't the scene's size, or there is no camera yet.
static TexBackend *mvec_taa(VkCommandBuffer cb, TexBackend *b, uint64_t frame) {
    TexBackend *db = mvec_depth ? vk_tex(mvec_depth, false) : NULL;
    uint32_t w = b->width, h = b->height;
    if (!mvec_vectors_img || mvec_vectors_img->width != w || mvec_vectors_img->height != h || !db || !db->image ||
        db->width != w || db->height != h)
        return NULL;
    if (!g_vk.storage_ext) {  // (the R8 / R16F / RG16F / RG32UI storage images: every desktop and handheld GPU has them)
        static bool logged;
        if (!logged) LOG("[taa] unavailable: the device lacks shaderStorageImageExtendedFormats\n");
        logged = true;
        return NULL;
    }
    float jit[2], nr, fr, fov;
    if (!mvec_camera_now(jit, &nr, &fr, &fov)) return NULL;
    static uint64_t last = ~0ull;
    static uint32_t lw, lh;
    static int n;
    static float pj[2];
    bool valid = last != ~0ull && last + 1 == frame && w == lw && h == lh;
    int c = n, p = n ^ 1;  // (this frame's half of each pair, last frame's)
    n ^= 1;
    const VkImageUsageFlags S = VK_IMAGE_USAGE_STORAGE_BIT;
    const VkFormat F16 = VK_FORMAT_R16G16B16A16_SFLOAT, R8 = VK_FORMAT_R8_UNORM;
    // The light TAA, one pass (shaders.c taa_lite), unless SAVAGEWIND_TAA=full: the seven passes below, FSR 3.1's
    // whole reconstruction, cost the GPU ~2.5 ms at 1440p and ~6 ms at 4K on an RTX 3060 (TAA took 20-30 fps off)
    static int full = -1;
    if (full < 0) full = getenv("SAVAGEWIND_TAA") && !strcmp(getenv("SAVAGEWIND_TAA"), "full");
    if (!full) {
        TexBackend *hist[2] = {post_image_ex(11, w, h, F16, S), post_image_ex(12, w, h, F16, S)};
        TexBackend *out = post_image_ex(31, w, h, F16, S);
        static const VkComponentMapping id = {0};
        float flip = nvn_window_origin() == 0 ? -1.0f : 1.0f;
        // (which of the 8 phases this is, from the jitter's x: Halton 2's are 1/2, 1/4, 3/4, 1/8, 5/8, 3/8, 7/8, 1/16)
        int x16 = (int)lroundf((jit[0] * (float)w * 0.5f + 0.5f) * 16.0f), phase = x16 & 1 || x16 < 2 || x16 > 14 ? 7 : x16 / 2 - 1;
        float pc[16] = {(float)w, (float)h, 1.0f / (float)w, 1.0f / (float)h, jit[0] * (float)w * 0.5f,
                        -jit[1] * flip * (float)h * 0.5f, 0, 0, 0, 0, 0, 0, valid ? 1.0f : 0.0f, 8.0f, (float)phase, 0};
        VkImageView in[] = {vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT),
                            post_view(mvec_vectors_img),
                            vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT),
                            post_view(hist[p])};
        // (16: here the last luma of each of the 8 phases, RG32 uint; the seven passes never run in the same session)
        TexBackend *o[] = {hist[c], out, post_image_ex(16, w, h, VK_FORMAT_R32G32_UINT, S)};
        vk_full_barrier(cb);
        cpost_pass(cb, "taa_lite.comp", in, 4, o, 3, pc, w, h);
        vk_full_barrier(cb);
        gp_mark(cb, "post taa end");
        last = frame;
        lw = w, lh = h;
        return out;
    }
    uint32_t w2 = (w + 1) / 2, h2 = (h + 1) / 2, w4 = (w2 + 1) / 2, h4 = (h2 + 1) / 2, w8 = (w4 + 1) / 2, h8 = (h4 + 1) / 2;
    TexBackend *dil = post_image_ex(16, w, h, VK_FORMAT_R32G32B32A32_SFLOAT, S);
    TexBackend *luma[2] = {post_image_ex(17, w, h, VK_FORMAT_R16_SFLOAT, S), post_image_ex(18, w, h, VK_FORMAT_R16_SFLOAT, S)};
    TexBackend *recon = post_image_ex(19, w, h, VK_FORMAT_R32_UINT, S | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    TexBackend *sh[3] = {post_image_ex(20, w2, h2, VK_FORMAT_R16G16_SFLOAT, S), post_image_ex(21, w4, h4, VK_FORMAT_R16G16_SFLOAT, S),
                         post_image_ex(22, w8, h8, VK_FORMAT_R16G16_SFLOAT, S)};
    TexBackend *shade = post_image_ex(23, w2, h2, R8, S);
    TexBackend *react = post_image_ex(24, w, h, VK_FORMAT_R8G8B8A8_UNORM, S);
    TexBackend *acc[2] = {post_image_ex(25, w, h, R8, S), post_image_ex(26, w, h, R8, S)};
    TexBackend *lock = post_image_ex(27, w, h, R8, S);
    TexBackend *lumah[2] = {post_image_ex(28, w, h, F16, S), post_image_ex(29, w, h, F16, S)};
    TexBackend *instab = post_image_ex(30, w, h, R8, S);
    TexBackend *hist[2] = {post_image_ex(11, w, h, F16, S), post_image_ex(12, w, h, F16, S)};
    TexBackend *out = post_image_ex(31, w, h, F16, S);
    static const VkComponentMapping id = {0};
    VkImageView color = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView depth = vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView vec = post_view(mvec_vectors_img);
    float flip = nvn_window_origin() == 0 ? -1.0f : 1.0f;
    float J[2] = {jit[0] * (float)w * 0.5f, -jit[1] * flip * (float)h * 0.5f};  // (render pixels, y down)
    double dn = nr, df = fr;  // (view depth from the window's: the projection's z row, OpenGL style)
    float A = (float)(-(df + dn) / (df - dn)), B = (float)(-2.0 * df * dn / (df - dn));
    bool gl = nvn_depth_mode() == 0;  // (depth -1..1 in clip space: the window's 0..1 is twice that, minus 1)
    float pc[16] = {(float)w, (float)h, 1.0f / (float)w, 1.0f / (float)h, J[0], J[1], valid ? pj[0] : J[0], valid ? pj[1] : J[1],
                    A, B, gl ? 2.0f : 1.0f, gl ? -1.0f : 0.0f, valid ? 1.0f : 0.0f, 8.0f, 0, 0};
    vk_full_barrier(cb);
    VkClearColorValue inf = {.uint32 = {0x7F800000u, 0, 0, 0}};
    VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    rec_CmdClearColorImage(cb, recon->image, VK_IMAGE_LAYOUT_GENERAL, &inf, 1, &rr);
    {
        VkImageView in[] = {color, vec, depth};
        TexBackend *o[] = {dil, luma[c], recon};
        cpost_pass(cb, "taa_prepare.comp", in, 3, o, 3, pc, w, h);
    }
    {
        pc[14] = (float)w2, pc[15] = (float)h2;
        VkImageView in[] = {post_view(dil), post_view(luma[c]), post_view(luma[p])};
        cpost_pass(cb, "taa_shade_src.comp", in, 3, &sh[0], 1, pc, w2, h2);
        pc[14] = (float)w4, pc[15] = (float)h4;
        VkImageView i1[] = {post_view(sh[0])};
        cpost_pass(cb, "taa_shade_down.comp", i1, 1, &sh[1], 1, pc, w4, h4);
        pc[14] = (float)w8, pc[15] = (float)h8;
        VkImageView i2[] = {post_view(sh[1])};
        cpost_pass(cb, "taa_shade_down.comp", i2, 1, &sh[2], 1, pc, w8, h8);
        pc[14] = (float)w2, pc[15] = (float)h2;
        VkImageView i3[] = {post_view(sh[0]), post_view(sh[1]), post_view(sh[2])};
        cpost_pass(cb, "taa_shade.comp", i3, 3, &shade, 1, pc, w2, h2);
        pc[14] = pc[15] = 0;
    }
    {
        VkImageView in[] = {post_view(dil), vec, post_view(acc[p]), post_view(shade), post_view(luma[c])};
        TexBackend *o[] = {recon, react, acc[c], lock};
        cpost_pass(cb, "taa_reactivity.comp", in, 5, o, 4, pc, w, h);
    }
    {
        VkImageView in[] = {post_view(dil), post_view(react), post_view(luma[c]), post_view(lumah[p])};
        TexBackend *o[] = {lumah[c], instab};
        cpost_pass(cb, "taa_instability.comp", in, 4, o, 2, pc, w, h);
    }
    {
        // (testing) SAVAGEWIND_TAA_VIEW=<frame>:<1-7>,... (ascending): a mask over the image from that frame on
        // (shaders.c taa_resolve; 0: none)
        static const char *view_next = (const char *)1;
        static int view;
        if (view_next == (const char *)1) view_next = getenv("SAVAGEWIND_TAA_VIEW");
        while (view_next && *view_next) {
            char *e;
            unsigned long long at = strtoull(view_next, &e, 10);
            if (frame < at || *e != ':') break;
            view = (int)strtol(e + 1, &e, 10);
            view_next = *e == ',' ? e + 1 : NULL;
        }
        pc[14] = (float)view;
        VkImageView in[] = {color, post_view(dil), post_view(react), post_view(instab), post_view(hist[p]), post_view(lock)};
        TexBackend *o[] = {hist[c], out};
        cpost_pass(cb, "taa_resolve.comp", in, 6, o, 2, pc, w, h);
    }
    vk_full_barrier(cb);
    gp_mark(cb, "post taa end");
    last = frame;
    lw = w, lh = h;
    pj[0] = J[0], pj[1] = J[1];
    return out;
}

// AMD FSR 3.1 (Video > Upscaler FSR 3; fsr3.h) or FSR 4 (Upscaler FSR 4; fsr_api.h): the scene b (render size, jittered: output_scale.c rt_persp_offset with
// FSR's sequence, rt_jitter_set_phases) to ow x oh (post image 13), from this frame's motion vectors (just filled), the
// scene depth (as R32F, post image 14) and the reactive mask (the vectors' .z as R8, post image 15). The vectors are
// clip-space NDC differences (y up, the image's y down: mvec_fill.frag), FSR wants the UV offset to where the pixel was:
// (-x / 2, y / 2), its motion vector scale over the render size. Its jitter is in render pixels, y down. NULL when an
// input is missing (no camera yet, sizes that differ) or FSR failed: the scene goes on without it.
typedef struct { Fsr3Dispatch d; int api; } FsrJob;
static _Atomic int fsr3_failed;
// The recorder thread: AMD's DLLs when asked for (their failing, logged there and remembered by fsr_api_usable: the
// built-in FSR 3.1 in their place, from this frame on, without the history of the other upscaler), else the built-in one.
static void fsr3_run(void *arg) {
    FsrJob *j = arg;
    bool amd_ok = j->api && fsr_api_dispatch(&j->d, j->api);
    if (j->api && !amd_ok) j->d.reset = true;
    if (!amd_ok && !(fsr3_available() && fsr3_dispatch(&j->d))) atomic_store(&fsr3_failed, 1);
}

// Intel XeSS through the recorder thread too (the same reason FSR 3's is: the library records into the command buffer
// itself, and waiting for the recorder from the translating thread costs it ~0.18 ms a frame where it is the limit).
// xess_dispatch opens and closes the layouts of its inputs around the library's own commands; nothing it does may be
// queued from the recorder thread itself, so it takes that path when recorder.c says so.
typedef struct { Fsr3Dispatch d; } XessJob;
static void xess_run(void *arg) {
    XessJob *j = arg;
    if (!xess_dispatch(&j->d)) atomic_store(&xess_failed, 1);
}

static TexBackend *fsr3_scene(VkCommandBuffer cb, TexBackend *b, uint32_t ow, uint32_t oh) {
    uint64_t frame = renderer_present_count();
    TexBackend *v = mvec_vectors_img, *db = mvec_depth ? vk_tex(mvec_depth, false) : NULL;
    float jit[2], nr, fr, fov;
    const char *why = mvec_filled != frame ? "no vectors this frame" : !v || v->width != b->width || v->height != b->height ? "vectors' size"
                    : !db || !db->image || db->width != b->width || db->height != b->height ? "depth's size"
                    : ow < b->width || oh < b->height ? "output smaller" : !mvec_camera_now(jit, &nr, &fr, &fov) ? "no camera" : NULL;
    static const char *lwhy;
    if (why != lwhy && why) LOG("[fsr3] skipped: %s (scene %ux%u, vectors %ux%u, depth %ux%u)\n", why, b->width, b->height,
                                v ? v->width : 0, v ? v->height : 0, db ? db->width : 0, db ? db->height : 0);
    lwhy = why;
    if (why) return NULL;
    uint32_t w = b->width, h = b->height;
    static const VkComponentMapping id = {0};
    TexBackend *dep = post_image(14, w, h, VK_FORMAT_R32_SFLOAT), *rea = post_image(15, w, h, VK_FORMAT_R8_UNORM);
    TexBackend *out = post_image_ex(13, ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
    float pc[8] = {0};
    VkImageView di[3] = {vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT)};
    gp_mark(cb, "FSR 3 depth copy");
    post_pass(cb, "fsr3_depth.frag", di, 1, dep, pc, false);
    VkImageView ri[3] = {post_view(v)};
    static int reactive = -1;  // SAVAGEWIND_FSR3_REACTIVE=0: (testing) no reactive mask (all zero)
    if (reactive < 0) reactive = !getenv("SAVAGEWIND_FSR3_REACTIVE") || atoi(getenv("SAVAGEWIND_FSR3_REACTIVE")) != 0;
    float rpc[8] = {reactive ? 1.0f : 0.0f};
    gp_mark(cb, "FSR 3 reactive mask");
    post_pass(cb, "fsr3_reactive.frag", ri, 1, rea, rpc, false);
    vk_full_barrier(cb);
    float flip = nvn_window_origin() == 0 ? -1.0f : 1.0f;  // (the game's NDC y to clip y: mvec_fill.frag's a.x)
    static uint64_t last = ~0ull, last_ns;
    uint64_t ns = SDL_GetTicksNS();
    Fsr3Dispatch d = {
        .dev = g_vk.dev, .phys = g_vk.phys, .cb = cb,
        .color = {b->image, b->format, w, h}, .depth = {dep->image, dep->format, w, h},
        .motion = {v->image, v->format, w, h}, .reactive = {rea->image, rea->format, w, h},
        .output = {out->image, out->format, ow, oh},
        .jitter = {jit[0] * (float)w * 0.5f, -jit[1] * flip * (float)h * 0.5f},
        .motion_scale = {-0.5f * (float)w, 0.5f * (float)h},
        .dt_ms = last_ns && ns > last_ns ? (float)((ns - last_ns) / 1e6) : 16.7f,
        .near_ = nr, .far_ = fr, .fov_y = fov,
        .sharpness = g_settings.sharpening / 10.0f,
        .quality = upscale_quality_now(),  // (XeSS's own setting: vulkan/xess.cpp xess_quality)
        .reset = last == ~0ull || last + 1 != frame,
    };
    last_ns = ns;
    // Upscaler FSR 4, or SAVAGEWIND_FSR3_API=1: AMD's DLLs (fsr_api.h); else the built-in FSR 3.1 (fsr3.h).
    // Intel XeSS (UPSCALE_XESS) runs the same inputs through libxess.dll (vulkan/xess.h) instead.
    bool xess = g_settings.upscaler == UPSCALE_XESS && xess_usable();
    int api = !xess && rt_fsr4() ? 4 : !xess && fsr3_api_wanted() ? 3 : 0;
    if (api && !fsr_api_usable(api)) api = 0;  // (it failed before: the built-in one from here on)
    static int last_api = -1;  // (another upscaler: its own history, from none)
    if (api != last_api) d.reset = true;
    last_api = api;
    if (xess) {
        // XeSS through the recorder thread, as FSR 3 below (the library records into cb itself). A new size or mode runs
        // xessVKInit there, with the frames before it waited for (xess.cpp init_for).
        gp_mark(cb, "XeSS upscaler");
        static XessJob jobs[8];  // (the recorder is never 8 frames behind: a submission a frame waits for it)
        static unsigned nj;
        XessJob *j = &jobs[nj++ & 7];
        j->d = d;
        j->d.color.view = post_view(b), j->d.motion.view = post_view(v), j->d.depth.view = post_view(dep);
        j->d.reactive.view = post_view(rea), j->d.output.view = post_view(out);
        ck_mark(cb, "XeSS", w, h, 0, 0, 0, 0);  // (a loss in its work: this mark begun, the next not, as DLSS's)
        rec_custom(xess_run, j);
        ck_mark(cb, "after XeSS", w, h, 0, 0, 0, 0);
        last = frame;
        vk_dyn_forget();  // (XeSS's own pipelines and sets were bound)
        vk_full_barrier(cb);
        rt_jitter_set_phases(xess_jitter_phases(w, ow));
        return out;  // (whether it worked is known a frame late, as FSR 3's: a failure shows from the next)
    }
    gp_mark(cb, api == 4 ? "FSR 4 upscaler" : "FSR 3 upscaler");
    // FidelityFX records into cb itself, and may wait for the device: the recorder thread makes the call, in its turn
    // (fsr3_run; with the recorder off, here and now). Waiting for the recorder and dispatching here cost this thread
    // ~0.18 ms a frame (RTX 3060, 1440p Quality), where it limits the frame rate. Whether it worked is known a frame
    // late: a failure leaves this frame's output undefined and the scene goes on without FSR from the next.
    if (atomic_load(&fsr3_failed)) return NULL;
    static FsrJob jobs[8];  // (the recorder is never 8 frames behind: a submission a frame waits for it)
    static unsigned nj;
    FsrJob *j = &jobs[nj++ & 7];
    j->d = d, j->api = api;
    ck_mark(cb, "FSR", w, h, 0, 0, 0, 0);
    rec_custom(fsr3_run, j);
    ck_mark(cb, "after FSR", w, h, 0, 0, 0, 0);
    gp_mark(cb, api == 4 ? "after FSR 4" : "after FSR 3");
    last = frame;
    vk_dyn_forget();  // (FSR's own pipelines and sets were bound)
    vk_full_barrier(cb);
    rt_jitter_set_phases((uint32_t)fsr3_jitter_phases(w, ow));
    return out;
}

// Inside the window image's rendering (device.c vk_frame_begin): the game image into (vx, vy, vw, vh).
void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    VkImageView src = post_process(cb, b, pv[6] > 0 ? vw / pv[6] : vw, pv[7] > 0 ? vh / pv[7] : vh);
    int filter = filter_in_window();
    float fpv[8] = {0, 0, 0, 0, 0, 0, 1, 1};
    if (filter && vw >= 16 && vh >= 16) {  // (whole window pixels: its stripes and grids are made of them)
        extern void vk_frame_suspend(void);
        extern void vk_frame_resume(void);
        bool f16 = b->format == VK_FORMAT_R16G16B16A16_SFLOAT || b->format == VK_FORMAT_R32G32B32A32_SFLOAT ||
                   b->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        vx = roundf(vx), vy = roundf(vy), vw = roundf(vw), vh = roundf(vh);
        vk_frame_suspend();
        src = post_view(screen_filter(cb, filter, src, pv + 4, pv[0] > 0.5f, false, f16, (uint32_t)vw, (uint32_t)vh,
                                      f16 ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM, NULL, 56));
        vk_frame_resume();
        pv = fpv;
    }
    // Accessibility > Colour vision: the whole picture (HUD included), after the anti-aliasing; off: present.frag.
    // The game's 8-bit image holds sRGB-encoded values (read raw); HDR's float picture (RGBA16F) is linear.
    float cm[9], cpc[12];
    bool cvd = colour_vision_matrix(cm);
    if (cvd) {
        bool lin = b->format == VK_FORMAT_R16G16B16A16_SFLOAT || b->format == VK_FORMAT_R32G32B32A32_SFLOAT ||
                   b->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        for (int i = 0; i < 3; i++) {
            cpc[i * 4] = cm[i * 3];
            cpc[i * 4 + 1] = cm[i * 3 + 1];
            cpc[i * 4 + 2] = cm[i * 3 + 2];
            cpc[i * 4 + 3] = 0;
        }
        cpc[3] = lin ? 1.0f : 0.0f;
    }
    VkPipeline p = present_pipeline_kind(vk_frame_format(), cvd ? PRESENT_CVD : PRESENT_PLAIN);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vk_dyn_forget();
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {vx, vy, vw, vh, 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    if (cvd) rec_CmdPushConstants(cb, present_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 32, 48, cpc);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &full);
}

static void save_view_png(TexBackend *b, VkImageView src, const char *path);

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
void renderer_save_texture_tex(TexBackend *b, const char *path) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    save_view_png(b, raw_view(b), path);
}

// (debug frames) each channel of a colour texture's level 0 as grey, <path> minus .png + _<channel>.png, and
// _L<layer> before that for the layers of an array (up to 8).
static void debug_save_channels(TexBackend *b, const char *path) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || b->base_type == VK_IMAGE_VIEW_TYPE_3D) return;
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    uint32_t ly0 = 0, ly1 = 7;  // SAVAGEWIND_DEBUG_TEXDUMP_LAYERS=<first>-<last> (default 0-7)
    uint32_t lv = getenv("SAVAGEWIND_DEBUG_TEXDUMP_LEVEL") ? (uint32_t)atoi(getenv("SAVAGEWIND_DEBUG_TEXDUMP_LEVEL")) : 0;  // (stretched)
    if (getenv("SAVAGEWIND_DEBUG_TEXDUMP_LAYERS")) sscanf(getenv("SAVAGEWIND_DEBUG_TEXDUMP_LAYERS"), "%u-%u", &ly0, &ly1);
    for (uint32_t ly = ly0; ly < b->layers && ly <= ly1; ly++)
        for (int ch = 0; ch < 4; ch++) {
            VkComponentSwizzle c = (VkComponentSwizzle)(VK_COMPONENT_SWIZZLE_R + ch);
            VkComponentMapping m = {c, c, c, VK_COMPONENT_SWIZZLE_ONE};
            char p2[300], lay[16] = "";
            if (b->layers > 1) snprintf(lay, sizeof lay, "_L%u", ly);
            snprintf(p2, sizeof p2, "%.*s%s_%c.png", (int)strlen(path) - 4, path, lay, "rgba"[ch]);
            save_view_png(b, vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, lv < b->levels ? lv : 0, 1, ly, 1, m, VK_IMAGE_ASPECT_COLOR_BIT), p2);
        }
}

static void save_view_png(TexBackend *b, VkImageView src, const char *path) {
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    if (strstr(path, "frame_")) memcpy(crop, vk_shot_crop(), sizeof crop);
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL));
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkPipeline p = present_pipeline(VK_FORMAT_R8G8B8A8_UNORM);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &wr);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vk_dyn_forget();
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    float pv[8] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
    rec_CmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    rec_CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_readback_sync();
    vk_save_png(path, out.ptr, w, h);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}

// (debugging) A 3D image's level 0 as the GPU holds it, raw texels (x, then y, then z), for comparing with what was
// uploaded (SAVAGEWIND_DUMP_TEX3D). debug_save_channels can't show 3D images.
static void debug_save_3d(TexBackend *b, const char *path) {
    uint32_t bpp = b->format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : b->format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16
                 : b->format == VK_FORMAT_R8_UNORM ? 1 : b->format == VK_FORMAT_R16_SFLOAT || b->format == VK_FORMAT_R8G8_UNORM ? 2 : 4;
    uint64_t size = (uint64_t)b->width * b->height * b->depth * bpp;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback(size);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, b->depth}};
    rec_CmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    vk_full_barrier(cb);
    renderer_flush();
    vk_readback_sync();
    FILE *f = fopen(path, "wb");
    if (f) fwrite(out.ptr, 1, size, f), fclose(f);
    LOG("[vk] 3D image %ux%ux%u vk format %d (%u bytes a texel) read back from the GPU: %s\n", b->width, b->height, b->depth,
        b->format, bpp, f ? path : "(not saved)");
}

// ================================================================== executor (renderer.m exec_list)
// (measuring) SAVAGEWIND_VK_LIST_STATS=1: how self-contained the command lists a frame calls are (whether each could be
// translated on its own): per list, the state its draws use that it did not set itself, and UpdateUniformBuffer writes
// another list's draws read. A "[lists]" line every 120 presents.
static struct { uint32_t set, inh, ubuf_set[2], tex_set[2], ubuf_inh, tex_inh; int draws, uub; } lst[8];
static struct { uint64_t lists, self, draws, self_draws, uub_lists, uub, cross, cat[32], ubuf_inh, tex_inh; } lsum;
static struct { uint64_t lo, hi; int list; } lst_uub[256];
static int lst_nuub, lst_id, lst_cur[8];
static uint32_t lst_cat(uint32_t op) {
    switch (op) {
    case CMD_BIND_PROGRAM: return 1u << 0;
    case CMD_BIND_BLEND: return 1u << 1;
    case CMD_BIND_CHANNEL_MASK: return 1u << 2;
    case CMD_BIND_COLOR: return 1u << 3;
    case CMD_BIND_DEPTH_STENCIL: return 1u << 4;
    case CMD_BIND_MULTISAMPLE: return 1u << 5;
    case CMD_BIND_POLYGON: return 1u << 6;
    case CMD_BIND_VERTEX_ATTRIB: return 1u << 7;
    case CMD_BIND_VERTEX_STREAM: return 1u << 8;
    case CMD_BIND_VERTEX_BUFFERS: return 1u << 9;
    case CMD_SET_TEXTURE_POOL: return 1u << 10;
    case CMD_SET_SAMPLER_POOL: return 1u << 11;
    case CMD_SET_RENDER_TARGETS: return 1u << 12;
    case CMD_SET_VIEWPORTS: return 1u << 13;
    case CMD_SET_SCISSORS: return 1u << 14;
    case CMD_SET_DEPTH_RANGES: return 1u << 15;
    case CMD_SET_BLEND_COLOR: return 1u << 16;
    case CMD_SET_STENCIL: return 1u << 17;
    case CMD_SET_POLYGON_OFFSET: return 1u << 18;
    case CMD_SET_PRIMITIVE_RESTART: return 1u << 19;
    case CMD_SET_LINE_WIDTH: return 1u << 20;
    case CMD_SET_DEPTH_CLAMP: return 1u << 21;
    case CMD_BIND_STORAGE_BUFFERS: return 1u << 22;
    default: return 0;
    }
}
static const char *const lst_names[] = {"program", "blend", "chmask", "color", "depthstencil", "multisample", "polygon",
                                        "vattrib", "vstream", "vbuffers", "texpool", "samplerpool", "targets", "viewports",
                                        "scissors", "depthranges", "blendcolor", "stencil", "polyoffset", "restart",
                                        "linewidth", "depthclamp", "storage"};
static void lst_begin(int depth) {
    if (depth < 1 || depth > 7) return;
    memset(&lst[depth], 0, sizeof lst[depth]);
    lst_cur[depth] = ++lst_id;
}
static void lst_op(int depth, CmdRec *r) {
    if (depth < 1 || depth > 7) return;
    lst[depth].set |= lst_cat(r->op);
    if (r->op == CMD_BIND_UNIFORM_BUFFERS && r->x[0] < 2)
        for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18; i++) lst[depth].ubuf_set[r->x[0]] |= 1u << (r->x[1] + i);
    if ((r->op == CMD_BIND_TEXTURES || r->op == CMD_BIND_TEXTURES_DEFERRED) && r->x[0] < 2)
        for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32; i++) lst[depth].tex_set[r->x[0]] |= 1u << (r->x[1] + i);
    if (r->op == CMD_UPDATE_UNIFORM_BUFFER) {
        lst[depth].uub++;
        if (lst_nuub < 256) lst_uub[lst_nuub++] = (__typeof__(lst_uub[0])){r->x[0] + r->x[2], r->x[0] + r->x[2] + r->x[3], lst_cur[depth]};
    }
}
static int lst_depth;  // (the list the draw in progress is in)
static void lst_draw(Prog *pr) {
    int d = lst_depth;
    if (d < 1 || d > 7) return;
    uint32_t all = (1u << 23) - 1 - (1u << 21) - (1u << 22);  // (depth clamp, storage: not always used)
    lst[d].inh |= all & ~lst[d].set;
    lst[d].draws++;
    ShaderInfo *si[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++) {
        uint32_t used = 0;
        for (int k = 3; k < 21; k++) if (si[sg]->cbuf_mask & (1u << k)) used |= 1u << (k - 3);
        if (used & ~lst[d].ubuf_set[sg]) lst[d].ubuf_inh = 1;
        uint32_t tu = 0;
        for (int i = 0; i < si[sg]->ntex; i++) {
            int slot = ((int)si[sg]->tex[i].handle_offset - 0x20) / 8;
            if (slot >= 0 && slot < 32) tu |= 1u << slot;
        }
        if (tu & ~lst[d].tex_set[sg]) lst[d].tex_inh = 1;
        for (int i = 0; i < 18; i++) {  // a constant buffer another list's UpdateUniformBuffer wrote
            Range u = st.ubuf[sg][i];
            if (!u.addr || !(used & (1u << i))) continue;
            for (int k = 0; k < lst_nuub; k++)
                if (lst_uub[k].list != lst_cur[d] && u.addr < lst_uub[k].hi && lst_uub[k].lo < u.addr + (u.size ? u.size : 256)) {
                    lsum.cross++;
                    break;
                }
        }
    }
}
static void lst_end(int depth) {
    if (depth < 1 || depth > 7) return;
    lsum.lists++;
    lsum.draws += lst[depth].draws;
    uint32_t inh = lst[depth].inh & ~((1u << 10) | (1u << 11));  // (the pools: set once a frame at the top)
    if (!inh && !lst[depth].ubuf_inh && !lst[depth].tex_inh) { lsum.self++; lsum.self_draws += lst[depth].draws; }
    for (int b = 0; b < 23; b++) if (lst[depth].draws && (lst[depth].inh >> b & 1)) lsum.cat[b]++;
    if (lst[depth].draws) { lsum.ubuf_inh += lst[depth].ubuf_inh; lsum.tex_inh += lst[depth].tex_inh; }
    if (lst[depth].uub) { lsum.uub_lists++; lsum.uub += lst[depth].uub; }
}
void vk_list_stats_frame(void) {
    stage_cpu_control_init();  // (device.c, each present)
    if (lst_on <= 0) return;
    static int n;
    lst_nuub = 0;
    if (++n % 120) return;
    char buf[1024];
    int o = snprintf(buf, sizeof buf, "[lists] 120 frames: %llu lists (%llu with draws self-contained, %llu of %llu draws), "
                     "%llu lists with %llu UpdateUniformBuffer, %llu constant-buffer bindings read another list's; "
                     "inherited by lists with draws: ubuf %llu tex %llu", (unsigned long long)lsum.lists,
                     (unsigned long long)lsum.self, (unsigned long long)lsum.self_draws, (unsigned long long)lsum.draws,
                     (unsigned long long)lsum.uub_lists, (unsigned long long)lsum.uub, (unsigned long long)lsum.cross,
                     (unsigned long long)lsum.ubuf_inh, (unsigned long long)lsum.tex_inh);
    for (int b = 0; b < 23 && o < (int)sizeof buf - 40; b++)
        if (lsum.cat[b]) o += snprintf(buf + o, sizeof buf - o, " %s %llu", lst_names[b], (unsigned long long)lsum.cat[b]);
    LOG("%s\n", buf);
    memset(&lsum, 0, sizeof lsum);
}

// Whether a state bind changes the state the program and pipeline keys are built from (the records hold what the
// bind stores, so the comparison is against exactly what the keys would read). BOTW binds its blend, polygon, colour
// and vertex layout state again for every draw, mostly to the values already bound: each such bind used to throw the
// last draw's keys away (key_gen), and the next draw built both shader keys and the 688-byte pipeline key again and
// hashed it.
extern _Atomic uint32_t g_nvn_program_sets;  // (objects.c: programs whose shaders were set, ever)
static uint32_t program_sets_seen;

// (this backend reads every record's data through REC_DATA: nvn.h short records)
__attribute__((constructor)) static void cmd_short_ok(void) { g_cmd_short_ok = true; }

static void exec_list(uint64_t handle, int depth) {
    uint64_t p = handle;
    if (depth == 0) { tex_gen[0]++; tex_gen[1]++; }
    if (lst_on < 0) lst_on = getenv("SAVAGEWIND_VK_LIST_STATS") != NULL;
    if (lst_on) lst_begin(depth);
    // The records were written by another core, so the first touch of each line misses the cache (a tenth of this
    // thread's time on the Steam Deck, at the read of r->op). The four fixed prefetches below fetched lines 4 to 11
    // records ahead, several times each, and too late across a run of binds, which are read in a few cycles each.
    // Instead each line is asked for once, a set distance ahead: the lines this record's bytes move the window over.
    // (OPT PREFETCH_CMDS: the distance in 64-byte lines, 0: the fixed prefetches.) A sublist is a few hundred bytes:
    // its window is shorter, so less is fetched past its end.
    const int pf_lines = OPT_VAL(PREFETCH_CMDS);
    const uint64_t pf_dist = (uint64_t)(depth ? (pf_lines > 8 ? 8 : pf_lines) : pf_lines) * 64;
    bool pf_fresh = true;
    // The lists a list calls are the models' own, recorded once and lying all over memory: nothing has fetched the
    // first line of one when its CMD_CALL runs, and that read waited for memory (on the Steam Deck about 700 cycles a
    // draw: two thirds of this function, a tenth of the thread). So the calls ahead in this list are looked up while
    // the ones before them run, and the first lines of the lists they name are asked for (OPT PREFETCH_CALLS: how
    // many calls ahead, 0: none; 1, 2 and 4 measured the same). pf_scan: how far this list has been looked through;
    // pf_ahead: the calls between here and there.
    const int pf_calls = OPT_VAL(PREFETCH_CALLS);
    uint64_t pf_scan = 0;
    int pf_ahead = 0;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        void *x = REC_DATA(r);
        if (pf_dist) {
            const char *a = (const char *)r + (pf_fresh ? 64 : pf_dist), *b = (const char *)r + pf_dist + r->size;
            pf_fresh = false;
            for (; a < b; a += 64) __builtin_prefetch(a);
        } else {
            __builtin_prefetch((const char *)r + 256);
            __builtin_prefetch((const char *)r + 320);
            __builtin_prefetch((const char *)r + 640);  // (a draw's records run to several hundred bytes: one more stride ahead)
            __builtin_prefetch((const char *)r + 704);
        }
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        if (g_debug_frame && getenv("SAVAGEWIND_LOG_OPS"))
            LOG("[op] %u depth %d: %llx %llx %llx %llx %llx\n", r->op, depth, (unsigned long long)r->x[0], (unsigned long long)r->x[1],
                (unsigned long long)r->x[2], (unsigned long long)r->x[3], (unsigned long long)r->x[4]);
        if (lst_on) { lst_op(depth, r); lst_depth = depth; }
        switch (r->op) {
        case CMD_UI_SCOPE:
            if ((r->x[0] & ~1ull) == NVN_UI_PANE_X) { marker_pane_x = r->f[0], marker_pane_y = r->f[1]; marker_on_screen = r->x[0] & 1; break; }
            marker_pane_x = marker_pane_y = 0, marker_on_screen = false;  // (a layout's own scope: no pane's offset of another layout)
            if (r->x[0]) hud_scope_enter(&hud_scope, (unsigned)r->x[0]);
            else hud_scope_leave(&hud_scope);
            if (r->x[0] & HUD_MIRROR) hud_mirror_anchor = hud_anchor_float(r->x[1]);
            break;
        case CMD_END:
            if (lst_on) lst_end(depth);
            return;
        case CMD_JUMP: p = r->x[0]; pf_fresh = true; pf_scan = 0; pf_ahead = 0; continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            if (pf_calls) {
                if (pf_ahead > 0) pf_ahead--;
                if (pf_scan <= p) { pf_scan = p + r->size; pf_ahead = 0; }
                for (int budget = 32; pf_scan && pf_ahead < pf_calls && budget > 0; budget--) {
                    const CmdRec *q = (const CmdRec *)(uintptr_t)pf_scan;
                    if (q->op == CMD_END || q->op == CMD_JUMP || !q->size) { pf_scan = 0; break; }  // (looked through)
                    if (q->op == CMD_CALL) {
                        const uint64_t *qh = REC_DATA(q);
                        for (uint64_t i = 0; i < q->x[0] && i < 2; i++) {
                            const char *t = (const char *)(uintptr_t)qh[i];
                            __builtin_prefetch(t); __builtin_prefetch(t + 64); __builtin_prefetch(t + 128); __builtin_prefetch(t + 192);
                        }
                        pf_ahead++;
                    }
                    pf_scan += q->size;
                }
            }
            if (g_debug_frame && getenv("SAVAGEWIND_LOG_OPS"))
                for (uint64_t i = 0; i < r->x[0] && i < 8; i++) LOG("[call] depth %d -> %llx\n", depth, (unsigned long long)h[i]);
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) {
                if (i + 1 < r->x[0]) __builtin_prefetch((const void *)(uintptr_t)h[i + 1]);  // (~2800 calls a frame)
                exec_list(h[i], depth + 1);
            }
            break;
        }
        case CMD_BIND_PROGRAM: {
            NvnProgram *np = (NvnProgram *)(uintptr_t)r->x[0];
            if (OPT_ON(KEY_GEN_DIFF)) {
                uint32_t sets = atomic_load_explicit(&g_nvn_program_sets, memory_order_relaxed);
                if (sets != program_sets_seen) program_sets_seen = sets;
                else if (np == st.program) break;
            }
            st.program = np;
            key_gen++;
            prog_key_gen++;
            break;
        }
        case CMD_BIND_BLEND: {
            const uint8_t *b = x;
            uint8_t *dst = st.blend[b[0] & 7];
            if (OPT_ON(KEY_GEN_DIFF) && !memcmp(dst, b, 8)) break;
            memcpy(dst, b, 8);
            key_gen++;
            break;
        }
        case CMD_BIND_CHANNEL_MASK:
            if (OPT_ON(KEY_GEN_DIFF) && !memcmp(&st.channel_mask, x, 4)) break;
            memcpy(&st.channel_mask, x, 4);
            key_gen++;
            break;
        case CMD_BIND_COLOR:
            if (OPT_ON(KEY_GEN_DIFF) && !memcmp(st.color_state, x, 4)) break;
            memcpy(st.color_state, x, 4);
            key_gen++;
            break;
        case CMD_BIND_DEPTH_STENCIL: memcpy(st.ds, x, 8); break;
        case CMD_BIND_MULTISAMPLE:
            if (OPT_ON(KEY_GEN_DIFF) && !memcmp(st.ms, x, 0x18)) break;
            memcpy(st.ms, x, 0x18);
            key_gen++;
            break;
        case CMD_BIND_POLYGON:
            if (OPT_ON(KEY_GEN_DIFF) && !memcmp(st.poly, x, 4)) break;
            memcpy(st.poly, x, 4);
            key_gen++;
            break;
        case CMD_BIND_VERTEX_ATTRIB: {
            int n = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            if (OPT_ON(KEY_GEN_DIFF) && n == st.nattrib && !memcmp(st.attrib, x, (size_t)n * 4)) break;
            st.nattrib = n;
            memcpy(st.attrib, x, (size_t)n * 4);
            key_gen++;
            prog_key_gen++;
            break;
        }
        case CMD_BIND_VERTEX_STREAM: {
            int n = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            if (OPT_ON(KEY_GEN_DIFF) && n == st.nstream && !memcmp(st.stream, x, (size_t)n * 8)) break;
            st.nstream = n;
            memcpy(st.stream, x, (size_t)n * 8);
            key_gen++;
            break;
        }
        case CMD_BIND_VERTEX_BUFFERS:
            if (r->x[0] < 16) nvn_bind_ranges(&st.vbuf[r->x[0]], x, r->x[1] < 16 - r->x[0] ? r->x[1] : 16 - r->x[0], "vertex", 0, r->x[0]);
            vbuf_gen++;
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            if (r->x[0] < 6 && r->x[1] < 18)
                nvn_bind_ranges(&st.ubuf[r->x[0]][r->x[1]], x, r->x[2] < 18 - r->x[1] ? r->x[2] : 18 - r->x[1], "constant", r->x[0], r->x[1]);
            if (r->x[0] < 6) ubuf_gen[r->x[0]]++;
            if (g_debug_frame && getenv("SAVAGEWIND_LOG_BINDS")) {
                LOG("[bind] ubuf stage %llu slots %llu+%llu:", (unsigned long long)r->x[0], (unsigned long long)r->x[1],
                    (unsigned long long)r->x[2]);
                for (uint64_t i = 0; i < r->x[2] && i < 18; i++) {
                    const uint64_t *rg = (const uint64_t *)((uint8_t *)x + i * 16);
                    LOG(" %llx+%llu", (unsigned long long)rg[0], (unsigned long long)rg[1]);
                }
                LOG("\n");
            }
            break;
        case CMD_BIND_STORAGE_BUFFERS: {
            if (r->x[0] < 6 && r->x[1] < 16) {
                uint64_t n = r->x[2] < 16 - r->x[1] ? r->x[2] : 16 - r->x[1];
                uint8_t before[16 * 16];  // (sbuf_gen: by value, whatever the switches say)
                memcpy(before, &st.sbuf[r->x[0]][r->x[1]], n * 16);
                nvn_bind_ranges(&st.sbuf[r->x[0]][r->x[1]], x, n, "storage", r->x[0], r->x[1]);
                if (memcmp(before, &st.sbuf[r->x[0]][r->x[1]], n * 16)) sbuf_gen[r->x[0]]++;
            }
            break;
        }
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            if (r->x[0] < 6) tex_gen[r->x[0]]++;
            if (g_debug_frame && getenv("SAVAGEWIND_LOG_BINDS")) {
                LOG("[bind] stage %llu slots %llu+%llu:", (unsigned long long)r->x[0], (unsigned long long)r->x[1],
                    (unsigned long long)r->x[2]);
                for (uint64_t i = 0; i < r->x[2] && i < 32; i++) {
                    uint64_t h;
                    memcpy(&h, (uint8_t *)x + i * 8, 8);
                    uint32_t tic = h & 0xFFFFF;
                    NvnTexture *t = h && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
                    if (t) LOG(" %ux%u/t%u/f%#x", t->width, t->height, t->target, t->format);
                    else LOG(" %llx", (unsigned long long)h);
                }
                LOG("\n");
            }
            break;
        case CMD_BIND_TEXTURES_DEFERRED:  // (stage, first, count, handles): the handles as they are now
            if (r->x[3] >= GUEST_LO && r->x[3] + r->x[2] * 8 <= GUEST_HI)
                for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                    memcpy(&st.tex[r->x[0]][r->x[1] + i], (const uint8_t *)(uintptr_t)r->x[3] + i * 8, 8);
            if (r->x[0] < 6) tex_gen[r->x[0]]++;
            break;
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++)
                memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; tex_gen[0]++; tex_gen[1]++; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState prev = st.rt;  // the same targets again: keep the pass (a restart = full barrier + reload)
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < st.rt.ncolor; i++) {
                st.rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                st.rt.cview[i] = rt->views[i];
                st.rt.has_cview[i] = rt->has_view[i];
            }
            st.rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            st.rt.dview = rt->dview;
            st.rt.has_dview = rt->has_dview;
            static int always = -1;
            if (always < 0) always = getenv("SAVAGEWIND_VK_PASS_RESTART") != NULL;
            if (always || memcmp(&prev, &st.rt, sizeof prev)) { st.rt_dirty = true; rt_gen++; key_gen++; prog_key_gen++; }
            // (with no pass open, a texture may have been made again at the same address with another format: the program
            // is looked up before begin_pass moves the keys)
            else if (!ps.open || !OPT_ON(KEY_GEN_DIFF)) { key_gen++; prog_key_gen++; }
            if (nfbrun && memcmp(&prev, &st.rt, sizeof prev)) fbdump_flush();
            if (logfb > 0 && !fbskip && memcmp(&prev, &st.rt, sizeof prev))
                LOG("[feedback] targets %d (%ux%u fmt %#x) depth %d after %u draws\n", st.rt.ncolor, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0,
                    st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->format : 0,
                    st.rt.depth != NULL, fb_draws);
            break;
        }
        case CMD_SET_VIEWPORTS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR: memcpy(st.blend_color, x, 16); break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            break;
        }
        case CMD_SET_LINE_WIDTH: st.line_width = r->f[0]; break;
        case CMD_SET_DEPTH_CLAMP: {
            // BOTW draws its sun shadow cascades (and its sun occlusion query) with depth clamp: casters nearer the
            // light than a cascade's near plane (the cliff over the Shrine of Resurrection, tree tops above the view)
            // are flattened onto it, not clipped. Clipped, the sun lit cave interiors, and what got clipped changed
            // with the cascades as the camera turned (tree shadows). Pipeline state (PipeState.depth_clamp).
            static int off = -1;  // SAVAGEWIND_NO_DEPTH_CLAMP=1: ignored (A/B tests)
            if (off < 0) off = getenv("SAVAGEWIND_NO_DEPTH_CLAMP") != NULL;
            static bool logged;
            if (r->x[0] && !logged) { logged = true; LOG("[nvn] SetDepthClamp on (depth clamp %s)\n", g_vk.depth_clamp ? "supported" : "not supported"); }
            st.depth_clamp = r->x[0] != 0 && !off;
            key_gen++;
            break;
        }
        case CMD_SET_RASTERIZER_DISCARD: {
            static int seen;  // (the first few changes: when and how often the game uses it)
            if (seen < 4 && (!seen || (r->x[0] != 0) != st.rasterizer_discard)) {
                seen++;
                LOG("[nvn] SetRasterizerDiscard %s (frame %llu, %llu draws discarded so far)\n", r->x[0] ? "on" : "off",
                    (unsigned long long)renderer_present_count(), (unsigned long long)stat_discarded);
            }
            st.rasterizer_discard = r->x[0] != 0;
            break;
        }
        case CMD_SET_POLYGON_OFFSET: memcpy(st.poly_offset, r->f, sizeof st.poly_offset); break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
        case CMD_CLEAR_COLOR: {
            snap_reason = "clear-color"; snapshots_invalidate(NULL);
            int index = (int)r->x[0];
            if (ENV_ONCE("SAVAGEWIND_LOG_CLEARS") && index < st.rt.ncolor && st.rt.color[index])
                LOG("[cclear] frame %llu idx %d %ux%u f%#x mask %#x\n", (unsigned long long)renderer_present_count(), index,
                    st.rt.color[index]->width, st.rt.color[index]->height, st.rt.color[index]->format, (uint32_t)r->x[2]);
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            break;
        }
        case CMD_CLEAR_TEXTURE: {
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t) break;
            snap_reason = "clear-texture"; snapshots_invalidate(NULL);
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
            vk_end_pass();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            snap_reason = "clear-depth"; snapshots_invalidate(NULL);
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
            }
            break;
        case CMD_DISPATCH: dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); break;
        case CMD_DRAW_ARRAYS: draw(r, false); break;
        case CMD_DRAW_ELEMENTS: draw(r, true); break;
        case CMD_UPDATE_UNIFORM_BUFFER:
            if (g_debug_frame && getenv("SAVAGEWIND_LOG_BINDS"))
                LOG("[bind] update ubuf %llx (size %llu) +%llu: %llu bytes\n", (unsigned long long)r->x[0], (unsigned long long)r->x[1],
                    (unsigned long long)r->x[2], (unsigned long long)r->x[3]);
            kernel_watch_write("UpdateUniformBuffer", r->x[0] + r->x[2], r->x[3]);
            stat_uub++;
            // The same bytes again (~1 update in 5 in the open world): the copies over the range stay good.
            if (!memcmp((void *)(uintptr_t)(r->x[0] + r->x[2]), x, r->x[3])) { stat_uub_same++; break; }
            mvec_guest_write(r->x[0] + r->x[2], r->x[0] + r->x[2] + r->x[3]);  // (mvec.c: a draw its thread has not read yet)
            memcpy((void *)(uintptr_t)(r->x[0] + r->x[2]), x, r->x[3]);
            hc_cpu_wrote(r->x[0] + r->x[2], r->x[3]);
            uub_note(r->x[0] + r->x[2], r->x[0] + r->x[2] + r->x[3]);  // (the shared copies over it are stale now)
            break;
        case CMD_BARRIER:
            if (logfb > 0 && !fbskip) LOG("[feedback] barrier %#llx after %u draws\n", (unsigned long long)r->x[0], fb_draws);
            break;
        case CMD_FENCE_SYNC: {
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = getenv("SAVAGEWIND_FENCE_FLUSH") ? 1 : 0;
            if (fence_flush) renderer_flush();
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            if (r->x[1]) nvn_sync_set_seq(r->x[1], renderer_fence_seq());
            break;
        }
        case CMD_REPORT_COUNTER: {
            // The game times its GPU work with these (two per frame) and picks its 3D resolution from that (docked:
            // 1600x900 down to 1280x720, a scene target of its own per size). Timed here they measured our command
            // translation, not GPU work, and the open world dropped to 1280x720 times the internal-resolution
            // scale. A PC GPU does that work in a fraction of the Switch's time: every counter of one of the game's
            // frames gets the same timestamp (no GPU time), so the game keeps 1600x900. Video > Advanced > Dynamic
            // resolution (on with the Potato preset), or SAVAGEWIND_VK_COUNTER=live: the time of each counter (as
            // before): the game lowers its 3D resolution when the frame takes long.
            uint64_t *out = (uint64_t *)(uintptr_t)r->x[1];
            uint32_t type = (uint32_t)r->x[0];
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            if (g_debug_frame && type != 0 && type != 16)
                LOG("[counter] type %u -> %llx after draw %llu (fs hash %016llx, rt %d %ux%u)\n", type, (unsigned long long)r->x[1],
                    (unsigned long long)stat_draws, (unsigned long long)g_cur_fs_hash, st.rt.ncolor,
                    st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : st.rt.depth ? st.rt.depth->width : 0,
                    st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : st.rt.depth ? st.rt.depth->height : 0);
            static int frozen = -1;
            if (frozen < 0) { const char *e = getenv("SAVAGEWIND_VK_COUNTER"); frozen = !e || strcmp(e, "live"); }
            static uint64_t frame_ts;
            static uint32_t last_type = ~0u;
            extern uint64_t vk_frame_counter(void);
            // The game's own counters used to drive Video > Advanced > Dynamic resolution from its GPU timings, but on
            // a PC they measure our command translation, not the GPU's work. They stay frozen: that setting is now
            // driven by the frame rate instead (nvn/output_scale.c dynamic_res_tick), so the game always keeps its
            // 1600x900 and our own scale decides how small the scene actually draws. SAVAGEWIND_VK_COUNTER=live:
            // as before, for testing the game's own behaviour.
            bool fixed = frozen;
            // (the time is taken at the first of a frame's start counters - type 16, then its timestamps, type 0: 16 16
            // 0 0 0 - not at our presents, which come from the game's own present call and not in order with these
            // lists: a present between a frame's start and end counters gave the pair a whole frame's time, after a
            // hitch the game dropped its 3D resolution to 1280x720 for a while, and DLSS, finding no world depth of
            // that size, sent those frames through FSR 1 - the distance lost its haze for a moment, #1346)
            if (fixed && ((type == 16 && last_type != 16) || !frame_ts)) frame_ts = SDL_GetTicksNS();
            if (type == 0 || type == 16) last_type = type;
            uint64_t ts = fixed ? frame_ts : SDL_GetTicksNS();
            if (type == 1 && out && oq_on() && !(!g_settings.lens_flare && report_is_sun(r))) {  // SAMPLES_PASSED: written once the queries' submission is done
                pthread_mutex_lock(&readback_lock);
                if (oq_nreports == 32) { pthread_mutex_unlock(&readback_lock); renderer_flush(); pthread_mutex_lock(&readback_lock); oq_apply(); }
                if (oq_nreports < 32) {
                    OqReport *p = &oq_reports[oq_nreports++];
                    p->addr = r->x[1]; p->seq = vk_pending_seq(); p->ts = ts; p->nq = oq_nrun;
                    memcpy(p->q, oq_run, sizeof p->q[0] * (size_t)oq_nrun);
                    if (oneshot_queries()) {  // (the game reads this frame's count, never an uncounted one: renderer_wait_seq)
                        pthread_mutex_lock(&seq_lock);
                        if (p->seq > oneshot_seq) oneshot_seq = p->seq;
                        pthread_mutex_unlock(&seq_lock);
                    }
                }
                pthread_mutex_unlock(&readback_lock);
                break;
            }
            kernel_watch_write("ReportCounter", r->x[1], 16);
            // (Lens flare off: the sun's report says 1 sample, not 0. The flare's strength is its share of the disc, so
            // it stays out of sight, but the sun still counts as seen: with 0, enemies stood still and did not chase,
            // at every draw distance, #1361)
            if (out) { out[0] = type == 1 && !g_settings.lens_flare && report_is_sun(r) ? 1 : 0; out[1] = ts; }
            break;
        }
        case CMD_RESET_COUNTER:
            if (r->x[0] == 1) { oq_counting = true; oq_nrun = 0; }  // SAMPLES_PASSED
            break;
        case CMD_COPY_TEXTURE_TO_TEXTURE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], r->x[6]); break; }
        case CMD_DOWNSAMPLE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); break; }
        case CMD_COPY_BUFFER_TO_TEXTURE: copy_buffer_to_texture(r->x[0], x); break;
        case CMD_COPY_TEXTURE_TO_BUFFER: copy_texture_to_buffer(x, r->x[3]); break;
        case CMD_COPY_BUFFER_TO_BUFFER:
            renderer_flush();
            kernel_watch_write("CopyBufferToBuffer", r->x[1], r->x[2]);
            memmove((void *)(uintptr_t)r->x[1], (void *)(uintptr_t)r->x[0], r->x[2]);
            hc_cpu_wrote(r->x[1], r->x[2]);
            guest_copy_flush();
            break;
        default: break;
        }
        p += r->size;
    }
}

void backend_execute(uint64_t handle) {
    readbacks_apply();
    ubo_check_done(false);  // (SAVAGEWIND_VK_UBO_CHECK: as soon after each submission is done as the lists come)
    SW_ZONE("backend_execute");
    { SW_ACC("exec_lock"); gpu_lock(); }
    if (g_debug_frame && getenv("SAVAGEWIND_LOG_OPS")) LOG("[submit] %llx\n", (unsigned long long)handle);
    PROF_T0();
    uint64_t exec_t0 = SDL_GetTicksNS();  // (always: the [perf] line's frame split, device.c)
    in_execute = true;
    {
        SW_ACC("exec");
        guest_copy_flush();  // (a new list: the game may have written the memory of the last one's copies since)
        hc_list_begin();
        exec_list(handle, 0);
        mvec_sync();  // (the game may write the list's memory from here on)
        tex_async_drain();
    }
    in_execute = false;
    PROF_ADD(prof_exec);
    if (prof) cum_exec += SDL_GetTicksNS() - prof_t0_;
    perfcount_add(PC_EXEC_NS, SDL_GetTicksNS() - exec_t0);
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = getenv("SAVAGEWIND_SYNC_SUBMIT") ? 1 : 0;
    if (sync_submit) renderer_flush();
    else renderer_submit();
    gpu_unlock();
}
