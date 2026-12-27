// Switches for changes that trade one code path for another (the Steam Deck frame time work). Each one is on by
// default and can be turned off without a rebuild: SAVAGEWIND_OPT_OFF=<name>,<name>,... (or "all") at start, or the
// `opt` control command while the game runs. A switch still off until measured is turned on at start with
// SAVAGEWIND_OPT_ON=<name>[=<value>],... So a change is measured against the code it replaced in one run, on the
// same frame, and a player can turn one off if it misbehaves on their machine.
// Read without a lock: an int that a frame sees change one draw early or late is harmless for all of these.
#pragma once

#include <stdbool.h>

#define BENCHOPT_LIST(X) \
    X(FSR1_ONE_SHARPEN, "fsr1_one_sharpen", "FSR 1: the sharpening setting goes into RCAS, no CAS pass after it") \
    X(CAS_NOISE, "cas_noise", "sharpening without TAA: CAS leaves a lone pixel alone (RCAS's noise measure), far detail doesn't turn to flickering dots") \
    X(SCENE_AREA_DOWN, "scene_area_down", "Render scale over 100%: the scene is averaged over each window pixel's area, not taken down by the composite's one bilinear tap (uneven at 125% and 150%: far detail flickered as it moved)") \
    X(SHADOW_TWIN_LAYER, "shadow_twin_layer", "shadow copy: only the layer a pass wrote goes to its depth twin") \
    X(SET_HASH_FAST, "set_hash_fast", "descriptor sets: told apart by a 128-bit product hash, 2 multiplies a binding for 8 (0: Beta 1's hash, its own fast one with SAVAGEWIND_VK_CPU_OPTS bit 16)") \
    X(KEY_GEN_DIFF, "key_gen_diff", "pipeline keys: a state bind that changes nothing does not rebuild them") \
    X(PREFETCH_CMDS, "prefetch_cmds", "command lists: each line fetched once, this many 64-byte lines ahead (0: as before)") \
    X(TEX_SAMPLE_LANES, "tex_sample_lanes", "static textures: the sampled change check hashes in four lanes") \
    X(PREFETCH_CALLS, "prefetch_calls", "command lists: the lists called this many calls ahead are fetched before their turn (0: not)") \
    X(SHORT_CMDS, "short_cmds", "command records carry only the arguments their reader uses (about 290 bytes a draw for 760); takes effect as lists are recorded") \
    X(DISPATCH_LEAN, "dispatch_lean", "indirect calls of the game code: 8-byte cache entries, no stack frame, a miss found by hash (0: as before, or Beta 1's per-thread table with SAVAGEWIND_VK_CPU_OPTS bit 1024; above 1: the core hand-over check only every that many calls)") \
    X(YIELD_FAST, "yield_fast", "a yield with no thread of the same or a better priority waiting for the core keeps it: no release, no wake-ups") \
    X(CORE_WAKE_ONE, "core_wake_one", "a core let go wakes only the thread that gets it next (0: every thread waiting for it)") \
    X(WINDOW_POLL, "window_poll", "the window loop takes its events every this many milliseconds (0, and on Windows: SDL's wait, which polls every millisecond while a controller is open)") \
    X(SUBMIT_BIG, "submit_big", "submissions: on 4 cores or fewer with the GPU overlap, a command list goes to the GPU in pieces of about 1200 draws, not 300 (SAVAGEWIND_VK_SUBMIT_DRAWS overrides)") \
    X(SET_IDENT, "set_ident", "descriptor sets: looked up by a hash of the buffer and image infos; the write structs are built only for a set not found") \
    X(VB_ONE_CALL, "vb_one_call", "vertex buffers: the streams a draw changes bound in one call (a run of streams), not one call each (Beta 1's batched binds, the same thing: their code, this switch)") \
    X(IB_FIRST_INDEX, "ib_first_index", "index buffers: bound at offset 0 of their buffer, the draw's offset passed as its first index") \
    X(SET_BIND_ONE, "set_bind_one", "descriptor sets: only the stage set that changed (with its dynamic offsets) is bound again") \
    X(PIPE_WHOLE, "pipe_whole", "graphics pipelines: a whole (optimized) pipeline from the driver's cache where it has one, else the fast-linked one until a low-priority thread has compiled the whole one (0: fast-linked only)") \
    X(DISPATCH_HAND, "dispatch_hand", "indirect calls: the core hand-over check reads the preempt flag in the thread's own Cpu (kernel.c keeps it, generated loops read it too), not its thread and its core's shared entry (0: as before)") \
    X(XLATE_LEAN, "xlate_lean", "translated shaders of draws, a sum: 1 inputs read without the multiply by w and by 1 / w, 2 saturate / fmin / fmax without NaN tests on RADV, 4 no tint code, 8 array layers not clamped before sampling, 16 float -> integer as the driver converts (RADV), 32 constant buffers read at a computed offset as words, 64 inputs over another input's w folded (127: all, 0: as before; each value keeps its own programs and pipelines, built when first drawn)") \
    X(FB_BARRIER, "fb_barrier", "draws that sample the color target they write (BOTW's terrain ORs bits into G-buffer target 0): 3 a barrier inside the pass before each one that follows a write to it, but none between terrain draws that OR the same constant (exact; the default), 1 before each one that follows a write (as before), 2 only after writes by other draws or clears (not exact: the terrain's flags differ), 0 none (they read what the caches give)") \
    X(SHADOW_LOWRES_COPY, "shadow_lowres_copy", "Shadow resolution above Console: draws of a pass 400 pixels wide or less (the game's size: BOTW's 200x112 and 100x56 effect passes) compare against the game's 448x448 copy of the cascades, not the cascades themselves (the game's own copy, as at Console; 0: every reader of the copy gets the cascades, as before)") \
    X(REC_TAIL, "rec_tail", "recorder ring: the recorder stores how far it has read once a run of packets is done (and every 64 KB of one, with a wake-up), not after every packet; the render thread reads that shared position only when the copy it last read says the ring is full (measured on the Steam Deck: +0.4% fps, render thread -0.3%; 0: stored after every packet. The render thread's side is Beta 1's too and always on now)") \
    X(TWIN_GEN, "twin_gen", "compute depth twins: refreshed only when their source was written since the last refresh (measured on the Steam Deck: Kakariko +0.7% fps, all CPU -1.1%; 0: before every dispatch, as before)") \
    X(DISP_FREE, "disp_free", "compute: no barrier between back-to-back dispatches whose storage and constant ranges do not overlap; acts with twin_gen on, whose refreshes record barriers of their own (measured on the Steam Deck with twin_gen: castle +0.8% fps, all CPU -0.7%; 0: a barrier between every two, as before)") \
    X(TEX_TRACK, "tex_track", "texture change checks (Linux, the guest heap's dma-buf): a static texture's whole pages are made read-only once it is hashed whole; one not written since needs no hash (only its partial end pages are hashed), a write traps and it is hashed whole and protected again (measured on the Steam Deck: castle +2.2% fps, render thread -0.64 ms; Kakariko +0.5%; 0: sampled as before, every page read-write. Where it acts, Beta 1's write watch, SAVAGEWIND_VK_CPU_OPTS bit 32 (Windows only), does not)") \
    X(CASCADE_CLEAR_ALL, "cascade_clear_all", "layered depth images whose layers are cleared one at a time, a pass each (BOTW's three shadow cascades): at the first layer's clear the whole image is cleared at once (vkCmdClearDepthStencilImage over every layer: RADV fast-clears only a clear of all layers), and the other layers' own clears that follow in the same chain of passes, with the same value and nothing drawn into them in between, are skipped; only where the last two frames each cleared every layer in one chain (measured on the Steam Deck: the cascades' clear row 0.34 -> 0.014 ms, castle +1.7-1.9% fps, Kakariko +1.8%; 0: each layer cleared as before)") \
    X(R8_DCC, "r8_dcc", "colour targets the game gives no flags (the 2400x1140 R8 among them), made for drawing into, never uploaded and never viewed in another format so far: made with a view format list of their own format (and its sRGB / UNORM twin), so RADV gives them DCC and fast clears; acts where such an image is made or made again (a flip reaches images made after it; a view in another format later falls back to the image's own, logged and counted as an unlisted view; 2: R8_UNORM targets only) (measured on the Steam Deck: the 2400x1140 R8 clear 0.17 -> 0.003 ms; 0: no list, as before)") \
    X(SET_REUSE, "set_reuse", "draw descriptor sets: each draw stage keeps its last set (program, every binding's inputs and what it made); a draw of the same program in the same submission and list keeps each constant buffer whose range (c1: the shader's constants, c0: the storage buffers) is bound again unchanged and was not written by UpdateUniformBuffer since, and the scale table and tint where their bytes are the same; when every binding comes out as before, the set is the last one (no hash, no lookup), else the set is looked up as before. Not while a patch may change a constant buffer (FXAA off, shadow texel, upsample, the HUD's output passes, the map capture, dialogues), with constant buffers read in place, or the sparse heap (measured on the Steam Deck: castle +3.05% fps, render thread -0.54 ms, 11.97 -> 11.43; 0: every binding made and the set looked up at every draw, as before. Beta 1's fragment material cache, SAVAGEWIND_VK_STAGE_REUSE or the low bits of SAVAGEWIND_VK_CPU_OPTS, off by default, sits in front of it when on)") \
    X(VDYN_GW, "vdyn_gw", "vertex data shaders write (gw): 1, Beta 1's rule for BOTW's rain ring (#956: rain as streaks on a GPU a frame behind), samples every small fetch of it and copies it once its 1 MB region is marked; 0 reads it in place and never samples it, as before Beta 1. On the Steam Deck the region marked at the castle holds GPU-written vertex data that many draws read: 1 copies 4-5x the vertex data (51 -> 251 MB/s), and 0 measured +0.4% fps at 15 W, too little to bring the rain bug back") \
    X(READBACK_KEEP, "readback_keep", "a linear render target's readback buffer is kept for the next readback that fits, not destroyed. Each was a dedicated allocation (a GEM create, VA map and mmap, then unmap, munmap and close): ~6.6 a frame at the castle and ~7.6 in Kakariko on the Steam Deck (BOTW reads back its sky, exposure and other small targets every frame). Measured at 15 W, in one start: castle +1.7% fps, render thread -0.89 ms (-8.3%), all threads -1.3 ms; Kakariko +3.0% fps, render -1.46 ms (-16.8%), all -2.5 ms; page faults 518 / 1752 a second -> 0; pictures the same. 0: made and destroyed each time, as before") \
    X(GCOPY_TAGS, "gcopy_tags", "the guest copy table (cpuopts bit 64) looked up through a 64 KB tag array: one cache line a lookup, a way's entry read only on a key match (the same entries and answers). Measured at 15 W, in one start: castle +0.55% fps, render thread -0.7%; Kakariko +0.14% fps, render -0.6%") \
    X(GSNAP_CS_W, "gsnap_cs_w", "compute shaders that store: the storage buffers of these slots (a mask, bit i slot i, 4095 all twelve) are copied into VRAM before the dispatch, read and written there, and copied back into the game's memory by the GPU after it (a scattered store to the imported host memory costs ~45 ns over PCIe). Translations change only when it is on at the start (SAVAGEWIND_OPT_ON=gsnap_cs_w=<mask>); set later, it acts only if it was on at the start. SAVAGEWIND_VK_GSNAP_CS_W_CHECK=1: in a debug frame each such dispatch also runs in place and the two results are compared ([gsnap-w] check). 0: in place, as before")

enum {
#define X(id, name, text) OPT_##id,
    BENCHOPT_LIST(X)
#undef X
    OPT_COUNT
};

extern int g_opt[OPT_COUNT];
#define OPT_ON(id) (__builtin_expect(g_opt[OPT_##id] != 0, 1))
#define OPT_VAL(id) (g_opt[OPT_##id])

void benchopt_control_init(void);  // the `opt` and `replay` control commands (developer mode)

// Frozen-frame replay (runtime/nvn/objects.c): the submission thread runs the frame it has just finished again and
// again, and the game waits. A workload that is the same every frame, for timing the renderer and comparing pictures.
void nvn_replay_set(bool on);
bool nvn_replay_on(void);
unsigned long long nvn_replay_frames(void);  // frames replayed since it was last turned on
