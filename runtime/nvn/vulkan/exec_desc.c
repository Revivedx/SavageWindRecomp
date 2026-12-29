// Descriptor sets of the Vulkan command executor: the constant buffers a draw binds, the shared sets of identical
// contents, and the two stage sets a draw writes (exec.c calls vk_exec_stage_set).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../benchopt.h"
#include "../../kernel.h"
#include "../../light_colour.h"
#include "../../rt.h"
#include "exec/internal.h"
#include "mvec.h"
#include "raytrace.h"
#include "record.h"

// Constant buffer k of a stage (renderer.m bind_cbufs), copied into transient memory.
VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    static const uint8_t zeros[0x10000];
    if (k == 0) {
        uint32_t drv[0x800 / 4] = {0};
        if (stage == 5) {
            drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
            for (int i = 0; i < 16; i++) {
                uint32_t *u = &drv[(0x210 + 16 * i) / 4];
                uint64_t ua = gsnap_cs.addr[i] ? gsnap_cs.addr[i] : st.ubuf[5][i].addr;
                u[0] = (uint32_t)ua; u[1] = (uint32_t)(ua >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
                uint32_t *e = &drv[(0x310 + 16 * i) / 4];
                uint64_t sa = gsnap_cs.saddr[i] ? gsnap_cs.saddr[i] : st.sbuf[5][i].addr;
                e[0] = (uint32_t)sa; e[1] = (uint32_t)(sa >> 32); e[2] = (uint32_t)st.sbuf[5][i].size;
            }
        } else {
            uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
            for (int i = 0; i < 16; i++) {
                uint32_t *e = &drv[(base + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[stage][i].addr;
                e[1] = (uint32_t)(st.sbuf[stage][i].addr >> 32);
                e[2] = (uint32_t)st.sbuf[stage][i].size;
            }
        }
        uint64_t size = si->cbuf_size[0] > sizeof drv ? sizeof drv : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (size < 0x500 && stage == 5) size = 0x500;
        return ubo_span(copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, size, 256), size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : 16;
        if (size < si->cbuf_size[1]) size = si->cbuf_size[1];
        VkDescriptorBufferInfo direct;
        if (ubo_direct(ss->code_addr + ss->const_offset, size, &direct)) return direct;  // (constants: never rewritten)
        return ubo_span(guest_copy(ss->code_addr + ss->const_offset, size), size);  // (constant: shared per submission)
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) return ubo_span(vk_transient_copy(zeros, size, 256), size);
    size = cbuf_copy_size(si, k, r);
    VkDescriptorBufferInfo direct;
    if (vk_exec_cbuf_patch(stage, k, r.addr, size, &direct)) return direct;
    if (ubo_direct(r.addr, size, &direct)) return direct;  // (an integrated GPU reads the game's memory itself)
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    return ubo_span(guest_copy(r.addr, size), size);
}

// Descriptor sets of identical contents within one submission are one set (the open world draws many objects with
// the same material textures and constants): saves the allocation and the update. SAVAGEWIND_VK_NO_SET_CACHE=1: off.
// Entries are told apart by two independent 64-bit hashes of the contents (no stored key: comparing ~700-byte keys
// from a 3 MB table cost more than the hashing).
#define SETC_TAB 4096
typedef struct { uint64_t seq, hash, hash2; VkDescriptorSetLayout layout; VkDescriptorSet set; uint32_t n; } SetEnt;
static SetEnt *setc;

// A 64x64 multiply folded to 64 bits (both halves of the product mixed in one mulq).
static inline uint64_t mum64(uint64_t a, uint64_t b) {
    unsigned __int128 r = (unsigned __int128)a * b;
    return (uint64_t)r ^ (uint64_t)(r >> 64);
}

static VkDescriptorSet set_finish(VkDescriptorSetLayout layout, VkWriteDescriptorSet *w, int n) {
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_VK_NO_SET_CACHE") != NULL;
    stat_sets++;
    SetEnt *e = NULL;
    uint64_t seq = vk_pending_seq() + (setc_gen << 40), h = 0, h2 = 0;
    if (!off && OPT_ON(SET_HASH_FAST)) {
        // Two 64-bit words a round through one 64x64 -> 128-bit product (komihash's round): 2 multiplies a binding in
        // one chain where the two chains below take 8. Both halves of the state are the entry's identity, as before.
        h = (uint64_t)(uintptr_t)layout ^ 0x243F6A8885A308D3ull;
        h2 = (uint64_t)n ^ 0x13198A2E03707344ull;
        for (int i = 0; i < n; i++) {
            uint64_t v0 = w[i].dstBinding | (uint64_t)w[i].descriptorType << 32, v1, v2, v3;
            if (w[i].pImageInfo) {
                v1 = (uint64_t)(uintptr_t)w[i].pImageInfo->sampler;
                v2 = (uint64_t)(uintptr_t)w[i].pImageInfo->imageView;
                v3 = w[i].pImageInfo->imageLayout;
            } else {
                v1 = (uint64_t)(uintptr_t)w[i].pBufferInfo->buffer;
                v2 = w[i].pBufferInfo->offset;
                v3 = w[i].pBufferInfo->range;
            }
            __uint128_t m = (__uint128_t)(h ^ v0) * (h2 ^ v1);
            h2 += (uint64_t)(m >> 64); h = h2 ^ (uint64_t)m;
            m = (__uint128_t)(h ^ v2) * (h2 ^ v3);
            h2 += (uint64_t)(m >> 64); h = h2 ^ (uint64_t)m;
        }
        {
            __uint128_t m = (__uint128_t)(h ^ 0xA4093822299F31D0ull) * (h2 ^ 0x082EFA98EC4E6C89ull);  // (a last round: every bit of both)
            h2 += (uint64_t)(m >> 64); h = h2 ^ (uint64_t)m;
        }
        if (!setc) setc = calloc(SETC_TAB, sizeof *setc);
        e = &setc[(h ^ (h >> 31)) & (SETC_TAB - 1)];
        if (e->seq == seq && e->hash == h && e->hash2 == h2 && e->layout == layout && e->n == (uint32_t)n) {
            stat_sets_reused++;
            return e->set;
        }
    } else if (!off) {
        bool fast = (vk_cpu_opts() & 16) != 0;  // (cpuopts bit 16: Beta 1's hash, where set_hash_fast is off)
        h = (uint64_t)(uintptr_t)layout;
        h2 = h ^ 0x6A09E667F3BCC909ull;
        for (int i = 0; i < n; i++) {
            uint64_t v[4];
            v[0] = w[i].dstBinding | (uint64_t)w[i].descriptorType << 32;
            if (w[i].pImageInfo) {
                v[1] = (uint64_t)(uintptr_t)w[i].pImageInfo->sampler;
                v[2] = (uint64_t)(uintptr_t)w[i].pImageInfo->imageView;
                v[3] = w[i].pImageInfo->imageLayout;
            } else {
                v[1] = (uint64_t)(uintptr_t)w[i].pBufferInfo->buffer;
                v[2] = w[i].pBufferInfo->offset;
                v[3] = w[i].pBufferInfo->range;
            }
            if (fast) {
                // (mask 16) the four words of a write are folded by two independent 64x64->128 multiplies (they run
                // side by side), so a write adds one multiply to the chain through the hash instead of four multiply-shift
                // steps for each of two hashes (llvm-mca, Zen 3: ~21 cycles a write before, ~6 now; a 10-write set was
                // ~210 cycles, 0.5-0.64 ms a frame in the open world). The second hash is the same fold mixed another way,
                // so the key is effectively 64 bits: a wrong hit needs a 2^-64 collision (~1e6 lookups a second).
                uint64_t t = mum64(v[1] ^ 0xA0761D6478BD642Full, v[2] ^ 0xE7037ED1A0B428DBull) ^
                             mum64(v[3] ^ 0x8EBC6AF09C88C6E3ull, v[0] ^ 0x589965CC75374CC3ull);
                h = mum64(h ^ t, 0x9E3779B97F4A7C15ull);
                h2 = (h2 ^ t) * 0xC2B2AE3D27D4EB4Full;
            } else
            for (int k = 0; k < 4; k++) {
                h = (h ^ v[k]) * 0x9E3779B97F4A7C15ull; h ^= h >> 29;
                h2 = (h2 ^ v[k]) * 0xC2B2AE3D27D4EB4Full; h2 ^= h2 >> 31;
            }
        }
        h ^= h >> 32;
        if (!setc) setc = calloc(SETC_TAB, sizeof *setc);
        e = &setc[(h ^ (h >> 31)) & (SETC_TAB - 1)];
        if (e->seq == seq && e->hash == h && e->hash2 == h2 && e->layout == layout && e->n == (uint32_t)n) {
            stat_sets_reused++;
            return e->set;
        }
    }
    VkDescriptorSet ds = vk_alloc_set(layout);
    for (int i = 0; i < n; i++) w[i].dstSet = ds;
    if (n) rec_UpdateDescriptorSets((uint32_t)n, w);
    if (e) {
        e->seq = vk_pending_seq() + (setc_gen << 40);  // (the set lives in this submission's pools)
        e->hash = h; e->hash2 = h2; e->layout = layout; e->set = ds; e->n = (uint32_t)n;
    }
    return ds;
}

// (opt set_ident) set_finish from the contents themselves: key[i] = binding | type << 32, and the entry's image info
// (combined image samplers) or buffer info. The same hash of the same values as set_finish's fast hash, so the two
// find each other's sets; the write structs are built only for a set not found (83% of the sets asked for are found).
static bool setc_off(void) {
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_VK_NO_SET_CACHE") != NULL;
    return off;
}
static VkDescriptorSet set_finish_ident(VkDescriptorSetLayout layout, int n, const uint64_t *key, const VkDescriptorImageInfo *ii,
                                        const VkDescriptorBufferInfo *bi) {
    stat_sets++;
    uint64_t seq = vk_pending_seq() + (setc_gen << 40);
    uint64_t h = (uint64_t)(uintptr_t)layout ^ 0x243F6A8885A308D3ull, h2 = (uint64_t)n ^ 0x13198A2E03707344ull;
    for (int i = 0; i < n; i++) {
        uint64_t v0 = key[i], v1, v2, v3;
        if ((uint32_t)(key[i] >> 32) == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
            v1 = (uint64_t)(uintptr_t)ii[i].sampler;
            v2 = (uint64_t)(uintptr_t)ii[i].imageView;
            v3 = ii[i].imageLayout;
        } else {
            v1 = (uint64_t)(uintptr_t)bi[i].buffer;
            v2 = bi[i].offset;
            v3 = bi[i].range;
        }
        __uint128_t m = (__uint128_t)(h ^ v0) * (h2 ^ v1);
        h2 += (uint64_t)(m >> 64); h = h2 ^ (uint64_t)m;
        m = (__uint128_t)(h ^ v2) * (h2 ^ v3);
        h2 += (uint64_t)(m >> 64); h = h2 ^ (uint64_t)m;
    }
    {
        __uint128_t m = (__uint128_t)(h ^ 0xA4093822299F31D0ull) * (h2 ^ 0x082EFA98EC4E6C89ull);
        h2 += (uint64_t)(m >> 64); h = h2 ^ (uint64_t)m;
    }
    if (!setc) setc = calloc(SETC_TAB, sizeof *setc);
    SetEnt *e = &setc[(h ^ (h >> 31)) & (SETC_TAB - 1)];
    if (e->seq == seq && e->hash == h && e->hash2 == h2 && e->layout == layout && e->n == (uint32_t)n) {
        stat_sets_reused++;
        return e->set;
    }
    VkDescriptorSet ds = vk_alloc_set(layout);
    if (n) {
        VkWriteDescriptorSet w[MAX_BIND];
        for (int i = 0; i < n; i++) {
            VkDescriptorType t = (VkDescriptorType)(uint32_t)(key[i] >> 32);
            bool img = t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)key[i],
                                          .descriptorCount = 1, .descriptorType = t, .pImageInfo = img ? &ii[i] : NULL,
                                          .pBufferInfo = img ? NULL : &bi[i]};
        }
        rec_UpdateDescriptorSets((uint32_t)n, w);
    }
    e->seq = seq;  // (the set lives in this submission's pools)
    e->hash = h; e->hash2 = h2; e->layout = layout; e->set = ds; e->n = (uint32_t)n;
    return ds;
}

// ---- (opt set_reuse) a draw stage's set from the last draw of the same program
// Consecutive draws mostly run the same program with the same buffers and textures bound. At Hyrule Castle (the c6
// hold log: ~3800 pairs of consecutive draws in frames 673-675, 2123, 2594, 2963): 88% the same program; of those,
// the fragment stage's constant buffers and textures all the same in 95%, the vertex stage's in 81%, single constant
// buffers in 99% / 96%. Without the particle draws (fs 916ac5cab15ef410: up to 60 a pass, ~800 of a frame's logged
// ~1100, every binding the same draw after draw, an UpdateUniformBuffer of one small buffer between them): 62% the same
// program, the fragment stage all the same in 76% of those with the same fragment shader, the vertex stage in 12%
// (scene draws change their object's constants and geometry), single constant buffers in 89% / 67%. Each stage_set
// still made every binding again - each constant buffer's bounds, the patches' tests, gw_overlaps, guest_copy's
// table, the driver constants' 2 KB, the scale table - hashed the set and probed the set cache, mostly to come to the
// set it had made for the draw before (the game's constant buffers are dynamic uniform buffers: a new copy of an
// object's constants changes the offset, not the set).
// Now each draw stage keeps its last stage_set: the program, the layout, and per binding (in the order the set is
// written: the same program's next call walks that list, not both stages' bindings twice) its inputs and what was
// made of them. A call of the same program in the same submission (the set and the
// copies live in its memory: vk_pending_seq with setc_gen), the same list generation (gcopy_gen: guest_copy's copies
// are the list's), the same set of memory shaders store to (gw_gen: gw_ubo_direct) and the same heap import keeps:
// - a constant buffer whose input is the same: c3 on its range as bound (cbuf_info's size follows from it and the
//   program's ShaderInfo), c1 the shader's constants (address and size: st.program's stage), c0 the stage's storage
//   buffers (sbuf_gen, moved only when one changes); and, for a copy, no UpdateUniformBuffer since over a range it
//   covers (guest_copy's own test: gcopy_last_mask and uub_serial when it was made). What it gets is what cbuf_info
//   would give: the same copy, or an equal one where guest_copy's table has let it go since (within the list nothing
//   else writes guest memory: guest_copy shares copies on that same ground); the zeros of an unbound buffer;
//   gw_ubo_direct's binding in place; the driver constants' copy (copy_dedupe: any copy of the same bytes);
// - the scale table and tint where their bytes are the same (copy_dedupe's own test, against this stage's last ones).
// Textures, storage buffers and the heap binding are made every time, as before, and compared. When every binding comes
// out as last time, the set is the last one (sets are written once, and live as long as their submission): no hash,
// no lookup, no write; only the dynamic offsets differ. Otherwise set_finish_ident with the bindings as made: the
// same arrays the old path hands it. Every texture_info, gsnap_info, gmem_info and mvec_history_info call is made as
// before, in the same order; cbuf_info and copy_dedupe calls are left out only where their answer is known.
// Not where a patch may change a constant buffer (cbuf_info): FXAA off (drw.fxaa_off), a bigger shadow map (drw.sdw_fix), a
// scaled half-size gather (drw.up_fix), and in the vertex stage hud_patch unless it is sure to return false having done
// nothing (sr_hud_quiet); nor with constant buffers read in place (ubo_direct, whose answer moves with uubt), the sparse
// heap (Windows: guest_direct commits pages), or without set_ident. Those calls, and compute, take the old path, which
// drops the stage's memo. Render thread only; a flip at any time is safe: the memo is used only while the switch is
// on, and every call with it off drops it.
typedef struct {
    uint32_t binding;           // the binding and its type (the set's list, for the same program's next call)
    VkDescriptorType type;
    uint64_t in0, in1;          // (constant buffers) what it was made from: see above
    uint64_t mask, serial;      // (copies) the UpdateUniformBuffer ranges it covers, and uub_serial when it was made
    VkDescriptorBufferInfo made;  // (constant buffers) as cbuf_info gave it (a dynamic one: its offset still in)
    VkDescriptorBufferInfo bi;  // what went into the set
    VkDescriptorImageInfo ii;
} SrBind;
typedef struct {
    bool valid;
    VkDescriptorSetLayout layout;
    const ShaderInfo *si;
    uint64_t seq, gen, gmem_size, heap;
    uint32_t gw;
    VkBuffer gmem;
    int nb, n, rows;
    bool has_rscale, has_tint;
    VkDescriptorSet set;
    float rs[65][4], tint[8];
    SrBind b[MAX_BIND];
} SrMemo;
#define SR_SLOTS 16
static SrMemo sr_memo[2][SR_SLOTS];

static inline uint32_t sr_slot(const ShaderInfo *si) {
    return (uint32_t)(((uintptr_t)si >> 5) ^ ((uintptr_t)si >> 13)) & (SR_SLOTS - 1);
}

void vk_exec_desc_reset(void) {
    memset(sr_memo, 0, sizeof sr_memo);
}

static bool sr_bi_eq(const VkDescriptorBufferInfo *a, const VkDescriptorBufferInfo *b) {
    return a->buffer == b->buffer && a->offset == b->offset && a->range == b->range;
}
extern bool control_tp_link_pos(float pos[3]);  // runtime/control_tp.c
// Where Link is, for the torch in his hand, with a colour chosen; else zeros. (Not in lc_info itself: with another branch
// it loses its data in the PGO profile)
static __attribute__((noinline)) void lc_link(float link[4]) {
    if (light_colour_any() && control_tp_link_pos(link)) link[3] = 1.0f;
    else memset(link, 0, 16);
}
// Light colours' block (runtime/light_colour.h): built when a colour changes, and one copy a submission
static VkDescriptorBufferInfo lc_info(void) {
    static uint64_t seq_ = ~0ull;
    static uint32_t serial_;
    static VkDescriptorBufferInfo bi_;
    static uint8_t d[LIGHT_COLOUR_BLOCK_BYTES];
    uint32_t serial = light_colour_serial();
    if (serial != serial_) light_colour_block(d), serial_ = serial, seq_ = ~0ull;
    if (seq_ != vk_pending_seq()) {
        lc_link((float *)(d + (LIGHT_KIND_COUNT * 4 + 2) * 16));
        bi_ = ubo_span(vk_transient_copy(d, sizeof d, 256), sizeof d);
        seq_ = vk_pending_seq();
    }
    return bi_;
}

static bool sr_ii_eq(const VkDescriptorImageInfo *a, const VkDescriptorImageInfo *b) {
    return a->sampler == b->sampler && a->imageView == b->imageView && a->imageLayout == b->imageLayout;
}

// The local light pass's block with ray traced shadows on (raytrace.h rtr_ll_data): one copy a submission, and
// another when its contents change (the frame's structure is built, a new frame's origin)
static VkDescriptorBufferInfo rt_ll_info(void) {
    static uint64_t seq_ = ~0ull;
    static VkDescriptorBufferInfo bi_;
    static uint32_t last[8];
    uint32_t d[8];
    rtr_ll_data(d, (float *)&d[4]);
    if (seq_ != vk_pending_seq() || memcmp(last, d, sizeof d)) {
        bi_ = ubo_span(vk_transient_copy(d, sizeof d, 256), sizeof d);
        seq_ = vk_pending_seq();
        memcpy(last, d, sizeof d);
    }
    return bi_;
}

static bool sr_eligible(int stage) {
    if (!OPT_ON(SET_IDENT) || !OPT_ON(SET_HASH_FAST) || setc_off() || ubo_direct_on != 0 || gmem_sparse) return false;
    if (drw.up_fix.sx > 0) return false;  // (up_patch, up_patch_frag)
    if (stage == 1) return !drw.fxaa_off && !(drw.sdw_fix.s > 1);  // (fxaa_patch, sdw_patch)
    return vk_exec_hud_quiet();
}

// (opt set_reuse; not Beta 1's stage_set_reuse in exec.c, the fragment material cache) stage_set (below) for a
// draw stage, with the memo; the same set, offsets and side effects (drw.tex_sc / drw.tex_wh)
static VkDescriptorSet stage_set_memo(const VkBindingInfo *binds, const uint8_t *idxs, int nb, bool has_rscale, bool has_tint,
                                       VkDescriptorSetLayout layout, int stage, ShaderInfo *si,
                                       const float *rscale_row0, const float tint[8], const VkDescriptorImageInfo *pre_ii,
                                       uint32_t *dyn, int *ndyn) {
    SrMemo *m = &sr_memo[stage][sr_slot(si)];
    uint64_t seq = vk_pending_seq() + (setc_gen << 40), gen = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    uint64_t heap = gmem_mapped ? 0 : kernel_heap_size();  // (guest_direct grows an import when the heap grew)
    VkBuffer gm0 = gmem_buf;  // (gmem_info, called for a storage binding, may grow the import during the call)
    uint64_t gs0 = gmem_size;
    bool same = m->valid && m->si == si && m->layout == layout && m->nb == nb && m->has_rscale == has_rscale &&
                m->has_tint == has_tint && m->seq == seq && m->gen == gen && m->gw == gw_gen && m->gmem == gm0 &&
                m->gmem_size == gs0 && m->heap == heap;
    bool changed = !same;
    bool may_submit = false;
    stat_sr_calls++;
    // The set's bindings in the order stage_set writes them: the same layout and ShaderInfo share the record list;
    // another's are picked from its bindings with stage_set's tests (its loop, then rscale / tint), so the walk over
    // the set's bindings is made only when the layout/ShaderInfo changed.
    int nl = same ? m->n : 0;
    if (!same) {
        int ndy = 0;
        for (int k = 0; k < nb; k++) {
            const VkBindingInfo *b = &binds[idxs[k]];
            bool take = (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32) ||
                        (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding == GMEM_BUFFER_INDEX && maxwell_gmem_bda) ||
                        (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding < 17) ||
                        (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && (b->binding == RT_LL_BINDING || b->binding == LC_BINDING)) ||
                        (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC && ndy < 32 && ++ndy) ||
                        b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            if (take) m->b[nl].binding = b->binding, m->b[nl].type = b->type, nl++;
        }
        if (has_rscale) m->b[nl].binding = 18, m->b[nl].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nl++;
        if (has_tint) m->b[nl].binding = 19, m->b[nl].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nl++;
    }
    struct { uint32_t binding, off; } dv[32];
    int nd = 0;
    uint64_t key[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    int n = 0;
    int sg = stage == 1 ? 1 : 0;
    for (; n < nl; n++) {
        SrBind *r = &m->b[n];
        uint32_t binding = r->binding;
        VkDescriptorType type = r->type;
        key[n] = binding | (uint64_t)type << 32;
        if (type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {  // (binding >= 32)
            int ti = (int)binding - 32;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { ii[n] = pre_ii[ti]; sc[0] = drw.tex_sc[sg][ti][0]; sc[1] = drw.tex_sc[sg][ti][1]; wh[0] = drw.tex_wh[sg][ti][0]; wh[1] = drw.tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) { may_submit = true; texture_info(stage, si, ti, &ii[n], sc, wh); }
            else if (binding == RT_MASK_BINDING) { may_submit = true; ii[n] = rtr_mask_info(); sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }  // (as stage_set)
            else if (binding == RT_REFL_BINDING) { may_submit = true; ii[n] = rtr_refl_info(); sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            else if (binding == RT_RADD_BINDING) { may_submit = true; ii[n] = rtr_radd_info(); sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            else if (binding == RT_GI_BINDING) { may_submit = true; ii[n] = rtr_gi_info(); sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            else { ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            if (ti < 64) {
                drw.tex_sc[sg][ti][0] = sc[0]; drw.tex_sc[sg][ti][1] = sc[1];
                drw.tex_wh[sg][ti][0] = wh[0]; drw.tex_wh[sg][ti][1] = wh[1];
            }
            if (!changed && !sr_ii_eq(&ii[n], &r->ii)) changed = true;
            r->ii = ii[n];
            continue;
        }
        if (type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && binding == GMEM_BUFFER_INDEX && maxwell_gmem_bda) {
            may_submit = true;
            bi[n] = gmem_info();
        } else if ((type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && binding < 17) || type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            int k = (int)binding;
            uint64_t in0, in1;
            if (k == 0) {  // (driver constants: of the stage's storage buffers, for a draw stage)
                in0 = sbuf_gen[stage], in1 = 0;
            } else if (k == 1) {  // (the shader's constants, stored after its code)
                const NvnShaderStage *ss = &st.program->stages[stage];
                in0 = ss->code_addr + ss->const_offset, in1 = ss->const_size;
            } else {
                int idx = k - 3;
                Range q = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
                in0 = q.addr, in1 = q.size;
            }
            bool keep = same && r->in0 == in0 && r->in1 == in1 && gmem_buf == gm0 && gmem_size == gs0;
            if (keep && r->mask && uub_serial != r->serial) {
                for (uint64_t mk = r->mask; mk && keep; mk &= mk - 1)
                    keep = uubt[__builtin_ctzll(mk)].serial <= r->serial;
            }
            if (keep) {
                stat_sr_kept++;
            } else {
                may_submit = true;
                gcopy_last_mask = 0;
                r->made = cbuf_info(stage, si, k, 0, 0, 0);
                r->in0 = in0, r->in1 = in1, r->mask = gcopy_last_mask, r->serial = uub_serial;
                stat_sr_made++;
            }
            bi[n] = r->made;
            if (type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                int j = nd++;  // (by binding: the order vkCmdBindDescriptorSets takes them in)
                while (j > 0 && dv[j - 1].binding > binding) { dv[j] = dv[j - 1]; j--; }
                dv[j].binding = binding;
                dv[j].off = (uint32_t)bi[n].offset;
                bi[n].offset = 0;
            }
        } else if (type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            may_submit = true;
            bi[n] = binding == MVEC_HISTORY_BINDING ? mvec_history_info()
                  : binding == RTR_CAP_BINDING      ? rtr_cap_info()
                  : binding == GSNAP_BUFFER_INDEX   ? gsnap_info(stage)
                  : binding == GMEM2_BUFFER_INDEX   ? gmem_info_hi()
                                                    : gmem_info();
        } else if (binding == RT_LL_BINDING) {
            may_submit = true;
            bi[n] = rt_ll_info();
        } else if (binding == LC_BINDING) {
            may_submit = true;
            bi[n] = lc_info();
        } else if (binding == 18) {  // (the scale table: row 0, then one per texture, as stage_set fills it)
            int rows = 1 + (si->ntex < 64 ? si->ntex : 64);
            float rs[65][4];
            if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
            else rs[0][0] = rs[0][1] = 1, rs[0][2] = rs[0][3] = 0;
            for (int t = 0; t < si->ntex && t < 64; t++)
                rs[1 + t][0] = drw.tex_sc[sg][t][0], rs[1 + t][1] = drw.tex_sc[sg][t][1], rs[1 + t][2] = rs[1 + t][3] = 0;
            if (same && m->rows == rows && !memcmp(m->rs, rs, (size_t)rows * 16)) {
                bi[n] = r->bi;
                stat_sr_kept++;
            } else {
                may_submit = true;
                bi[n] = ubo_span(copy_dedupe_in(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, (uint64_t)rows * 16, sizeof rs, 256), sizeof rs);
                m->rows = rows;
                memcpy(m->rs, rs, (size_t)rows * 16);
                stat_sr_made++;
            }
        } else {  // (19: the tint)
            float zero[8] = {0};
            const float *t = tint ? tint : zero;
            if (same && !memcmp(m->tint, t, 32)) {
                bi[n] = r->bi;
                stat_sr_kept++;
            } else {
                may_submit = true;
                bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, t, 32, 256), 32);
                memcpy(m->tint, t, 32);
                stat_sr_made++;
            }
        }
        if (!changed && !sr_bi_eq(&bi[n], &r->bi)) changed = true;
        r->bi = bi[n];
    }
    for (int i = 0; i < nd && dyn; i++) dyn[(*ndyn)++] = dv[i].off;
    VkDescriptorSet ds;
    if (!changed) {
        ds = m->set;
        stat_sets++, stat_sets_reused++;  // (as set_finish_ident counts a set it finds)
        stat_sr_sets++;
    } else {
        may_submit = true;
        ds = set_finish_ident(layout, n, key, ii, bi);
    }
    // (the bindings' records were written above; a submission, a new list generation or a new heap import during the
    // call - the image allocation's out-of-memory retry may submit, gmem_info may grow the import - and the memo is
    // not kept)
    m->valid = !may_submit || (vk_pending_seq() + (setc_gen << 40) == seq &&
               __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED) == gen &&
               gmem_buf == gm0 && gmem_size == gs0);
    m->layout = layout, m->si = si, m->nb = nb, m->has_rscale = has_rscale, m->has_tint = has_tint;
    m->seq = seq, m->gen = gen, m->gw = gw_gen;
    m->gmem = gm0, m->gmem_size = gs0, m->heap = heap, m->n = n, m->set = ds;
    return ds;
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
// dyn / ndyn: the offsets of its dynamic uniform buffers, by binding (ubo_dynamic_mark), appended.
// idxs / nb: the bindings of this set; has_rscale / has_tint: whether it binds cbuf 18 / 19 (prog_index_sets).
// The descriptor writes of one set: 11 KB, which made the frame of stage_set 15 KB, and a frame over one page is entered
// through ___chkstk_ms on Windows, a call that probes every page, for each of the 8,900 sets a frame (0.09 ms of the
// queue thread in a profile capture, with draw_'s own). With cpuopts bit 128 they live in static memory instead (the draw
// path runs on one thread, like the other statics here); a call made while one is in use (not known to happen) takes
// the stack copy.
typedef struct {
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    uint64_t key[MAX_BIND];  // (opt set_ident)
} PrepScratch;

static inline __attribute__((always_inline)) VkDescriptorSet stage_set_prepare_in(PrepScratch *scratch, const VkBindingInfo *binds, const uint8_t *idxs, int nb,
                                 bool has_rscale, bool has_tint, VkDescriptorSetLayout layout, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                 uint32_t *dyn, int *ndyn) {
    vk_exec_gmem_stage_prepare(stage, si);
    if (stage == 0 || stage == 1) {  // (opt set_reuse: a draw stage)
        if (OPT_ON(SET_REUSE) && !gx && !gy && !gz && sr_eligible(stage))
            return stage_set_memo(binds, idxs, nb, has_rscale, has_tint, layout, stage, si, rscale_row0, tint, pre_ii, dyn, ndyn);
        sr_memo[stage][sr_slot(si)].valid = false;  // (made the old way: the memo may no longer say what the next call would make)
    }
    struct { uint32_t binding, off; } dv[32];
    int nd = 0;
    VkWriteDescriptorSet *w = scratch->w;
    uint64_t *key = scratch->key;  // (opt set_ident: binding | type << 32, and no write structs unless the set is new)
    bool ident = OPT_ON(SET_IDENT) && OPT_ON(SET_HASH_FAST) && !setc_off();
    VkDescriptorBufferInfo *bi = scratch->bi;
    VkDescriptorImageInfo *ii = scratch->ii;
    int n = 0;
    int sg = stage == 1 ? 1 : 0;
    for (int k = 0; k < nb; k++) {
        const VkBindingInfo *b = &binds[idxs[k]];
        if (ident) key[n] = b->binding | (uint64_t)b->type << 32;
        else w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = VK_NULL_HANDLE, .dstBinding = b->binding,
                                           .descriptorCount = 1, .descriptorType = b->type};
        if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { ii[n] = pre_ii[ti]; sc[0] = drw.tex_sc[sg][ti][0]; sc[1] = drw.tex_sc[sg][ti][1]; wh[0] = drw.tex_wh[sg][ti][0]; wh[1] = drw.tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) texture_info(stage, si, ti, &ii[n], sc, wh);
            else if (b->binding == RT_MASK_BINDING) { ii[n] = rtr_mask_info(); sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            else if (b->binding == RT_REFL_BINDING) { ii[n] = rtr_refl_info(); sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            else if (b->binding == RT_RADD_BINDING) { ii[n] = rtr_radd_info(); sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            else if (b->binding == RT_GI_BINDING) { ii[n] = rtr_gi_info(); sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            else { ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            if (ti < 64) {
                drw.tex_sc[sg][ti][0] = sc[0]; drw.tex_sc[sg][ti][1] = sc[1];
                drw.tex_wh[sg][ti][0] = wh[0]; drw.tex_wh[sg][ti][1] = wh[1];
            }
            if (!ident) w[n].pImageInfo = &ii[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding == GMEM_BUFFER_INDEX && maxwell_gmem_bda) {
            bi[n] = gmem_info();
            if (!ident) w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding < 17) {
            bi[n] = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            if (!ident) w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC && nd < 32) {
            bi[n] = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            int dk = nd++;  // (by binding: the order vkCmdBindDescriptorSets takes them in)
            while (dk > 0 && dv[dk - 1].binding > b->binding) { dv[dk] = dv[dk - 1]; dk--; }
            dv[dk].binding = b->binding;
            dv[dk].off = (uint32_t)bi[n].offset;
            bi[n].offset = 0;
            if (!ident) w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            bi[n] = b->binding == MVEC_HISTORY_BINDING ? mvec_history_info()
                  : b->binding == RTR_CAP_BINDING      ? rtr_cap_info()
                  : b->binding == GSNAP_BUFFER_INDEX   ? gsnap_info(stage)
                  : b->binding == GMEM2_BUFFER_INDEX   ? gmem_info_hi()
                                                       : gmem_info();
            if (!ident) w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding == RT_LL_BINDING) {
            bi[n] = rt_ll_info();
            if (!ident) w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding == LC_BINDING) {
            bi[n] = lc_info();
            if (!ident) w[n].pBufferInfo = &bi[n];
        } else {
            continue;
        }
        n++;
    }
    if (has_rscale) {
        if (ident) key[n] = 18 | (uint64_t)VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER << 32;
        else w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = VK_NULL_HANDLE, .dstBinding = 18,
                                           .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
        if (!rscale_row0 && !si->ntex) {
            static uint64_t id_seq;
            static VkDescriptorBufferInfo id_bi;
            uint64_t seq = vk_pending_seq();
            if (id_seq != seq) {
                // (room for the declared 65 rows, as copy_dedupe_in's alloc: the descriptor's range must stay in the
                // buffer; only row 0 is read with no textures)
                static const float rs1[4] = {1, 1, 0, 0};
                VkSpan sp = vk_transient(sizeof(float[65][4]), 256);
                memcpy(sp.ptr, rs1, sizeof rs1);
                id_bi = ubo_span(sp, sizeof(float[65][4]));
                id_seq = vk_pending_seq();
            }
            bi[n] = id_bi;
        } else {
            int rows = 1 + (si->ntex < 64 ? si->ntex : 64);
            float rs[65][4];
            if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
            else rs[0][0] = rs[0][1] = 1, rs[0][2] = rs[0][3] = 0;
            for (int t = 0; t < si->ntex && t < 64; t++)
                rs[1 + t][0] = drw.tex_sc[sg][t][0], rs[1 + t][1] = drw.tex_sc[sg][t][1], rs[1 + t][2] = rs[1 + t][3] = 0;
            bi[n] = ubo_span(copy_dedupe_in(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, (uint64_t)rows * 16, sizeof rs, 256), sizeof rs);
        }
        if (!ident) w[n].pBufferInfo = &bi[n];
        n++;
    }
    if (has_tint) {
        if (ident) key[n] = 19 | (uint64_t)VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER << 32;
        else w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = VK_NULL_HANDLE, .dstBinding = 19,
                                           .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
        if (!tint) {
            static uint64_t zero_seq;
            static VkDescriptorBufferInfo zero_bi;
            uint64_t seq = vk_pending_seq();
            if (zero_seq != seq) {
                float zero[8] = {0};
                zero_bi = ubo_span(vk_transient_copy(zero, 32, 256), 32);
                zero_seq = vk_pending_seq();
            }
            bi[n] = zero_bi;
        } else {
            bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, tint, 32, 256), 32);
        }
        if (!ident) w[n].pBufferInfo = &bi[n];
        n++;
    }
    for (int i = 0; i < nd && dyn; i++) dyn[(*ndyn)++] = dv[i].off;
    if (ident) return set_finish_ident(layout, n, key, ii, bi);
    return set_finish(layout, w, n);
}

static __attribute__((noinline)) VkDescriptorSet stage_set_prepare_stack(const VkBindingInfo *binds, const uint8_t *idxs, int nb,
                                 bool has_rscale, bool has_tint, VkDescriptorSetLayout layout, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                 uint32_t *dyn, int *ndyn) {
    PrepScratch scratch;
    return stage_set_prepare_in(&scratch, binds, idxs, nb, has_rscale, has_tint, layout, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
}

VkDescriptorSet vk_exec_stage_set(const VkBindingInfo *binds, const uint8_t *idxs, int nb, bool has_rscale, bool has_tint,
                                  VkDescriptorSetLayout layout, int stage, ShaderInfo *si,
                                  const float *rscale_row0, const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz,
                                  const VkDescriptorImageInfo *pre_ii, uint32_t *dyn, int *ndyn) {
    static PrepScratch shared __attribute__((aligned(64)));
    static bool busy;
    if ((vk_cpu_opts() & 128) && !busy) {
        busy = true;
        VkDescriptorSet d = stage_set_prepare_in(&shared, binds, idxs, nb, has_rscale, has_tint, layout, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
        busy = false;
        return d;
    }
    return stage_set_prepare_stack(binds, idxs, nb, has_rscale, has_tint, layout, stage, si, rscale_row0, tint, gx, gy, gz, pre_ii, dyn, ndyn);
}
