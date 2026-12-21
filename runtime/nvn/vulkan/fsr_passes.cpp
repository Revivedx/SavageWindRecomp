// The passes of AMD's upscaler library on the GPU, one by one (fsr_passes.h)
#include "fsr_passes.h"

#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../rt.h"

enum { RING = 8, STEPS = 95, PIPES = 512, TYPES = VK_MAX_MEMORY_TYPES };

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;
static double tick_ns;
static uint32_t wave_min, wave_max, want_wave;
static VkQueryPool pool;

struct Pipe {
    VkPipeline p;
    uint32_t asked, wave;  // (subgroup sizes: what AMD's library asks for, what it was made with; 0: left to the driver)
};
static Pipe pipes[PIPES];
static int n_pipes;
static struct { double mb, largest; int n; } mem[TYPES];
static std::mutex lock;  // (pipelines and memory: a library may make them on threads of its own)

struct Step {
    const char *what;
    uint32_t x, y, z;
    int pipe;
    double ms;
};
static Step steps[STEPS];
static struct { bool used; int n; } ring[RING];
static int slot, n_steps, frames, barriers, bound;
static double copied_mb;
static VkCommandBuffer cur;  // (the library is recording into it)

bool fsr_passes_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *t = getenv("SAVAGEWIND_FSR4_TEST");
        on = t && atoi(t) == 3;
    }
    return on;
}

void fsr_passes_init(VkDevice d, VkPhysicalDevice phys, double ns) {
    dev = d, tick_ns = ns;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    VkPhysicalDeviceShaderIntegerDotProductProperties dot = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_PROPERTIES};
    VkPhysicalDeviceSubgroupSizeControlProperties sc = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES, &dot};
    VkPhysicalDeviceSubgroupProperties sg = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, &sc};
    VkPhysicalDeviceProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sg};
    vkGetPhysicalDeviceProperties2(phys, &p);
    if (sc.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) wave_min = sc.minSubgroupSize, wave_max = sc.maxSubgroupSize;
    VkQueryPoolCreateInfo q = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    q.queryType = VK_QUERY_TYPE_TIMESTAMP, q.queryCount = RING * (STEPS + 1);
    if (vkCreateQueryPool(dev, &q, nullptr, &pool) != VK_SUCCESS) pool = VK_NULL_HANDLE;
    LOG("[fsr-pass] subgroups of %u (%u to %u on request); packed 8-bit dot products in hardware: signed %s, unsigned %s, "
        "mixed %s\n", sg.subgroupSize, wave_min, wave_max,
        dot.integerDotProduct4x8BitPackedSignedAccelerated ? "yes" : "no",
        dot.integerDotProduct4x8BitPackedUnsignedAccelerated ? "yes" : "no",
        dot.integerDotProduct4x8BitPackedMixedSignednessAccelerated ? "yes" : "no");
}

bool fsr_passes_wave_ok(uint32_t wave) { return wave_min && wave >= wave_min && wave <= wave_max; }

void fsr_passes_context(uint32_t wave) {
    if (!fsr_passes_on()) return;
    std::lock_guard<std::mutex> g(lock);
    want_wave = wave && fsr_passes_wave_ok(wave) ? wave : 0;
    n_pipes = 0;
    memset(mem, 0, sizeof mem);
}

VkResult fsr_passes_pipelines(VkDevice d, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *ci,
                              const VkAllocationCallbacks *a, VkPipeline *out) {
    if (!fsr_passes_on() || n > 8) return vkCreateComputePipelines(d, cache, n, ci, a, out);
    VkComputePipelineCreateInfo c[8];
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo r[8];
    uint32_t asked[8];
    for (uint32_t i = 0; i < n; i++) {
        c[i] = ci[i];
        const VkBaseInStructure *s = (const VkBaseInStructure *)c[i].stage.pNext, *has = nullptr;
        for (; s; s = s->pNext)
            if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO) has = s;
        asked[i] = has ? ((const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *)has)->requiredSubgroupSize : 0;
        if (!want_wave || has) continue;  // (a size AMD's library asks for stays: the shader may rely on it)
        r[i] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, const_cast<void *>(c[i].stage.pNext),
                want_wave};
        c[i].stage.pNext = &r[i];
        c[i].stage.flags &= ~(VkPipelineShaderStageCreateFlags)VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT;
    }
    VkResult e = vkCreateComputePipelines(d, cache, n, c, a, out);
    if (e != VK_SUCCESS) return e;
    std::lock_guard<std::mutex> g(lock);
    for (uint32_t i = 0; i < n && n_pipes < PIPES; i++) pipes[n_pipes++] = {out[i], asked[i], asked[i] ? asked[i] : want_wave};
    return e;
}

void fsr_passes_memory(const VkMemoryAllocateInfo *i) {
    if (!fsr_passes_on() || i->memoryTypeIndex >= TYPES) return;
    std::lock_guard<std::mutex> g(lock);
    double mb = (double)i->allocationSize / (1 << 20);
    auto &t = mem[i->memoryTypeIndex];
    t.mb += mb, t.n++;
    if (mb > t.largest) t.largest = mb;
}

static void step(VkCommandBuffer cb, const char *what, uint32_t x, uint32_t y, uint32_t z) {
    if (cb != cur || n_steps >= STEPS) return;
    Step *s = &steps[n_steps++];
    s->what = what, s->x = x, s->y = y, s->z = z, s->pipe = bound;
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, (uint32_t)(slot * (STEPS + 1) + n_steps));
}
static VKAPI_ATTR void VKAPI_CALL bind(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
    vkCmdBindPipeline(cb, bp, p);
    if (cb != cur) return;
    bound = -1;
    for (int i = 0; i < n_pipes; i++)
        if (pipes[i].p == p) bound = i;
}
static VKAPI_ATTR void VKAPI_CALL dispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    vkCmdDispatch(cb, x, y, z);
    step(cb, "dispatch", x, y, z);
}
static VKAPI_ATTR void VKAPI_CALL dispatch_indirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o) {
    vkCmdDispatchIndirect(cb, b, o);
    step(cb, "indirect dispatch", 0, 0, 0);
}
static VKAPI_ATTR void VKAPI_CALL copy_buffer(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r) {
    vkCmdCopyBuffer(cb, s, d, n, r);
    for (uint32_t i = 0; cb == cur && i < n; i++) copied_mb += (double)r[i].size / (1 << 20);
    step(cb, "buffer copy", 0, 0, 0);
}
static VKAPI_ATTR void VKAPI_CALL copy_image(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
                                             const VkImageCopy *r) {
    vkCmdCopyImage(cb, s, sl, d, dl, n, r);
    step(cb, "image copy", n ? r->extent.width : 0, n ? r->extent.height : 0, 1);
}
static VKAPI_ATTR void VKAPI_CALL clear_image(VkCommandBuffer cb, VkImage im, VkImageLayout l, const VkClearColorValue *v, uint32_t n,
                                              const VkImageSubresourceRange *r) {
    vkCmdClearColorImage(cb, im, l, v, n, r);
    step(cb, "image clear", 0, 0, 0);
}
static VKAPI_ATTR void VKAPI_CALL barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f,
                                          uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni,
                                          const VkImageMemoryBarrier *i) {
    vkCmdPipelineBarrier(cb, s, d, f, nm, m, nb, b, ni, i);
    if (cb == cur) barriers++;
}

PFN_vkVoidFunction fsr_passes_proc(const char *name) {
    if (!fsr_passes_on()) return nullptr;
    static const struct { const char *name; PFN_vkVoidFunction f; } t[] = {
        {"vkCmdBindPipeline", (PFN_vkVoidFunction)bind},
        {"vkCmdDispatch", (PFN_vkVoidFunction)dispatch},
        {"vkCmdDispatchIndirect", (PFN_vkVoidFunction)dispatch_indirect},
        {"vkCmdCopyBuffer", (PFN_vkVoidFunction)copy_buffer},
        {"vkCmdCopyImage", (PFN_vkVoidFunction)copy_image},
        {"vkCmdClearColorImage", (PFN_vkVoidFunction)clear_image},
        {"vkCmdPipelineBarrier", (PFN_vkVoidFunction)barrier},
    };
    for (auto &e : t)
        if (!strcmp(e.name, name)) return e.f;
    return nullptr;
}

void fsr_passes_begin(VkCommandBuffer cb, bool count) {
    if (!fsr_passes_on() || !pool) return;
    slot = (slot + 1) % RING;
    const uint32_t base = (uint32_t)(slot * (STEPS + 1));
    if (ring[slot].used) {  // (this slot's last frame, RING back: the GPU is done with it, or it is left out)
        uint64_t t[STEPS + 1];
        int n = ring[slot].n;
        if (vkGetQueryPoolResults(dev, pool, base, (uint32_t)n + 1, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            for (int i = 0; i < n; i++)
                if (t[i + 1] > t[i]) steps[i].ms += (double)(t[i + 1] - t[i]) * tick_ns / 1e6;
            frames++;
        }
    }
    ring[slot].used = count;
    cur = cb, n_steps = barriers = 0, bound = -1, copied_mb = 0;
    vkCmdResetQueryPool(cb, pool, base, STEPS + 1);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, pool, base);
}

void fsr_passes_end(void) {
    if (!cur) return;
    ring[slot].n = n_steps;
    cur = VK_NULL_HANDLE;
}

void fsr_passes_report(const char *variant, bool list) {
    if (!fsr_passes_on() || !pool) return;
    double sum = 0;
    for (int i = 0; i < n_steps; i++) sum += steps[i].ms;
    const double f = frames ? frames : 1;
    LOG("[fsr-pass] %s: %.2f ms in %d steps, %d barriers, %.1f MB copied a frame (%d frames)\n", variant, sum / f, n_steps,
        barriers, copied_mb, frames);
    std::lock_guard<std::mutex> g(lock);
    for (int i = 0; list && i < TYPES; i++)
        if (mem[i].n)
            LOG("[fsr-pass]   memory type %d (flags %#x): %.1f MB in %d, the largest %.1f MB\n", i,
                (unsigned)mp.memoryTypes[i].propertyFlags, mem[i].mb, mem[i].n, mem[i].largest);
    for (int i = 0; list && i < n_steps; i++) {
        const Step *s = &steps[i];
        const Pipe *p = s->pipe >= 0 && strstr(s->what, "dispatch") ? &pipes[s->pipe] : nullptr;
        char where[96] = "";
        if (p && p->wave) snprintf(where, sizeof where, ", pipeline %d, subgroups of %u (AMD asks %u)", s->pipe, p->wave, p->asked);
        else if (p) snprintf(where, sizeof where, ", pipeline %d, subgroups as the driver likes", s->pipe);
        LOG("[fsr-pass]   %2d %6.3f ms %s %ux%ux%u%s\n", i, s->ms / f, s->what, s->x, s->y, s->z, where);
    }
    for (auto &s : steps) s.ms = 0;
    for (auto &r : ring) r.used = false;
    frames = 0;
}
