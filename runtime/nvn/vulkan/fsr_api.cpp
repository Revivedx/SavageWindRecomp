// AMD's FSR API: FSR 4 and AMD's FSR 3.1 through the FSR SDK 2.4.0's signed DLLs (fsr_api.h)
#include "perfmon.h"
#include "fsr_api.h"
#include "fsr_passes.h"

#include <atomic>
#include <math.h>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>

#include "../../rt.h"
extern "C" {
#include "../output_scale.h"
}

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include "../../paths.h"
#define __declspec(x)  // (ffx_api.h marks its functions dllexport; only their types are used here)
// Linux: AMD ships no library, so this loads fsr4-vk's amd_fidelityfx_upscaler_vk.so, which exports the FSR API itself (no loader) and holds FSR 4 only.
// It differs from AMD's DLLs in what it takes: the device from the SDK's older backend description (make_context),
// VK_EXT_descriptor_buffer on the device (device.c),
// its inputs in SHADER_READ_ONLY_OPTIMAL as COMPUTE_READ, float colour, and an exposure image unless the context works out its own (fsr_api_dispatch)
#define FSR_SO "amd_fidelityfx_upscaler_vk.so"
#endif
#include <FidelityFX/api/api/include/vk/ffx_api_vk.h>
#include <FidelityFX/api/upscalers/include/ffx_upscale.h>

extern "C" void vk_pipelines_enter(void);  // (device.c)
extern "C" void vk_pipelines_leave(void);
static PfnFfxCreateContext create_context;
static PfnFfxDestroyContext destroy_context;
static PfnFfxQuery query;
static PfnFfxDispatch dispatch;
static char not_found[2400];  // (where the library was looked for, when no file was there)

extern "C" bool fsr_api_present(void) {
    static int have = -1;
    if (have >= 0) return have;
    have = 0;
#ifdef _WIN32
    // (from the game's folder only, by its full path; the loader finds the upscaler DLL next to itself)
    wchar_t path[MAX_PATH + 64];
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(path, L'\\');
    if (!slash) return false;
    wcscpy(slash + 1, L"amd_fidelityfx_loader_vk.dll");
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        WideCharToMultiByte(CP_UTF8, 0, path, -1, not_found, sizeof not_found, NULL, NULL);
        return false;
    }
    HMODULE m = LoadLibraryW(path);
    if (!m) {
        LOG("[fsr] amd_fidelityfx_loader_vk.dll did not load (error %lu)\n", (unsigned long)GetLastError());
        return false;
    }
    create_context = (PfnFfxCreateContext)(void *)GetProcAddress(m, "ffxCreateContext");
    destroy_context = (PfnFfxDestroyContext)(void *)GetProcAddress(m, "ffxDestroyContext");
    query = (PfnFfxQuery)(void *)GetProcAddress(m, "ffxQuery");
    dispatch = (PfnFfxDispatch)(void *)GetProcAddress(m, "ffxDispatch");
    if (!create_context || !destroy_context || !query || !dispatch) {
        LOG("[fsr] amd_fidelityfx_loader_vk.dll lacks the FSR API's functions\n");
        return false;
    }
    have = 1;
#else
    // (SAVAGEWIND_FSR4_LIB, else next to the executable, else in the data folder: an AppImage's own folder is read-only)
    char path[1200] = "";
    const char *env = getenv("SAVAGEWIND_FSR4_LIB");
    if (env && *env) snprintf(path, sizeof path, "%s", env);
    else if (!rt_resource(FSR_SO, NULL, path, sizeof path)) snprintf(path, sizeof path, "%s/" FSR_SO, rt_data_root());
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (env && *env) snprintf(not_found, sizeof not_found, "%s (SAVAGEWIND_FSR4_LIB)", path);
        else snprintf(not_found, sizeof not_found, FSR_SO " next to the executable, and %s", path);
        return false;
    }
    fclose(f);
    void *m = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!m) {
        LOG("[fsr] %s did not load (%s)\n", path, dlerror());
        return false;
    }
    create_context = (PfnFfxCreateContext)dlsym(m, "ffxCreateContext");
    destroy_context = (PfnFfxDestroyContext)dlsym(m, "ffxDestroyContext");
    query = (PfnFfxQuery)dlsym(m, "ffxQuery");
    dispatch = (PfnFfxDispatch)dlsym(m, "ffxDispatch");
    if (!create_context || !destroy_context || !query || !dispatch) {
        LOG("[fsr] %s lacks the FSR API's functions\n", path);
        return false;
    }
    LOG("[fsr] loaded %s\n", path);
    have = 1;
#endif
    return have;
}

// The versions the DLL offers for this device: the highest of each major version (ids from the DLL's own query, as
// AMD asks: never hard-coded; the list has no promised order)
static uint64_t ver_id[5];
static uint32_t ver_key[5];  // (minor and patch number of the version kept, to keep the highest)
static char ver_name[5][32];
static std::atomic<bool> ver_have[5];
static bool amd_gpu;
static bool answered;  // (the DLL listed its versions)

static void layout(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from, b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}

// SAVAGEWIND_FSR4_TEST=1 (#1610: on an RX 6800 XT FSR 4 took about three times what AMD measures): the GPU time of AMD's
// dispatch in the log, FSR4_TEST_FRAMES frames each of: as usual, its pipelines without the device's bounds checks on
// buffers (robustBufferAccess, VK_EXT_pipeline_robustness), the inputs handed over in the layout AMD's manual asks for,
// and both. Twice over, then as usual. SAVAGEWIND_FSR4_VARIANT=0-3: that one, all the time. =2: as usual only, on a device
// made without those bounds checks at all (device.c), for AMD's Windows driver, which has no pipeline robustness.
// =3: each pass by itself (fsr_passes.h), on a device with every feature AMD's sample turns on (device.c): as usual, and
// with its shaders at 32 and at 64 lanes (those AMD's library asks no wave size for).
// Each line also says the GPU's clock and power meanwhile: a GPU at a third of its clock takes three times as long.
#define FSR4_TEST_FRAMES 400
#define FSR4_TEST_SKIP 100  // (after a switch: a context made again, its history, the GPU's clock)
#define FSR4_TEST_RING 8
extern "C" bool vk_pipeline_robustness(void);  // (device.c)
enum { VAR_NO_ROBUST = 1, VAR_READ_LAYOUT = 2, VAR_WAVE32 = 4, VAR_WAVE64 = 8 };
static int variant;
static int norobust_pipes;
static const char *variant_name(void) {
    static const char *const n[4] = {"as usual", "no bounds checks", "read-only layouts", "no bounds checks, read-only layouts"};
    return variant == VAR_WAVE32 ? "32 lanes" : variant == VAR_WAVE64 ? "64 lanes" : n[variant & 3];
}
static int variant_next(void) {  // (0 again after the last one)
    if (!fsr_passes_on()) return (variant + 1) & 3;
    if (!variant && fsr_passes_wave_ok(32)) return VAR_WAVE32;
    return variant != VAR_WAVE64 && fsr_passes_wave_ok(64) ? VAR_WAVE64 : 0;
}

static VkResult VKAPI_PTR compute_pipelines(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                            const VkAllocationCallbacks *a, VkPipeline *out) {
    if (!(variant & VAR_NO_ROBUST) || !vk_pipeline_robustness() || n > 8) return fsr_passes_pipelines(dev, cache, n, ci, a, out);
    VkComputePipelineCreateInfo c[8];
    VkPipelineRobustnessCreateInfoEXT r[8];
    for (uint32_t i = 0; i < n; i++) {
        r[i] = {VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT, ci[i].pNext};
        r[i].storageBuffers = r[i].uniformBuffers = r[i].vertexInputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT;
        r[i].images = VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT_EXT;
        c[i] = ci[i];
        c[i].pNext = &r[i];
    }
    norobust_pipes += (int)n;
    return vkCreateComputePipelines(dev, cache, n, c, a, out);
}

static struct {
    VkQueryPool pool;
    bool used[FSR4_TEST_RING];
    int slot, frames, count, round;
    double sum, lo, hi, ns, mhz, watts;
    int sensed;
    bool on, done, device;
} tm;

static void test_begin(const Fsr3Dispatch *d) {  // (before the context is looked at: it picks this frame's variant)
    static int mode = -1;
    if (mode < 0) {
        const char *v = getenv("SAVAGEWIND_FSR4_VARIANT"), *t = getenv("SAVAGEWIND_FSR4_TEST");
        mode = t && atoi(t) ? 1 : 0;
        tm.device = t && atoi(t) == 2;
        if (v) variant = atoi(v) & 3;
        if (mode) {
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(d->phys, &p);
            tm.ns = p.limits.timestampPeriod;
            VkQueryPoolCreateInfo q = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            q.queryType = VK_QUERY_TYPE_TIMESTAMP, q.queryCount = 2 * FSR4_TEST_RING;
            tm.on = p.limits.timestampComputeAndGraphics && vkCreateQueryPool(d->dev, &q, nullptr, &tm.pool) == VK_SUCCESS;
            LOG("[fsr-test] GPU time of AMD's upscaler: %s, pipelines without bounds checks %s\n", tm.on ? "on" : "no timestamps here",
                tm.device ? "only (the whole device's are off)" : vk_pipeline_robustness() ? "possible" : "not possible here");
            if (tm.on && fsr_passes_on()) fsr_passes_init(d->dev, d->phys, tm.ns);
        }
    }
    if (!tm.on) return;
    tm.slot = (tm.slot + 1) % FSR4_TEST_RING;
    if (tm.used[tm.slot]) {  // (this slot's last frame, FSR4_TEST_RING back: the GPU is done with it, or it is left out)
        uint64_t t[2];
        if (vkGetQueryPoolResults(d->dev, tm.pool, 2 * tm.slot, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
            tm.frames > FSR4_TEST_SKIP && t[1] > t[0]) {
            double ms = (double)(t[1] - t[0]) * tm.ns / 1e6;
            if (!tm.count || ms < tm.lo) tm.lo = ms;
            if (!tm.count || ms > tm.hi) tm.hi = ms;
            tm.sum += ms, tm.count++;
        }
    }
    if (tm.frames > FSR4_TEST_SKIP && tm.frames % 50 == 0) {
        PerfStats ps;
        perfmon_snapshot(&ps);
        if (ps.gpu_clock_mhz > 0) tm.mhz += ps.gpu_clock_mhz, tm.watts += ps.gpu_power_w > 0 ? ps.gpu_power_w : 0, tm.sensed++;
    }
    if (++tm.frames > FSR4_TEST_FRAMES + FSR4_TEST_SKIP) {
        int n = tm.sensed ? tm.sensed : 1;
        LOG("[fsr-test] %ux%u -> %ux%u, %s: %.2f ms on the GPU (%.2f to %.2f, %d frames), GPU at %.0f MHz, %.0f W\n",
            d->color.width, d->color.height, d->output.width, d->output.height,
            tm.device ? "no bounds checks on the device" : variant_name(), tm.count ? tm.sum / tm.count : 0, tm.lo, tm.hi,
            tm.count, tm.mhz / n, tm.watts / n);
        fsr_passes_report(variant_name(), !tm.round);
        tm.frames = tm.count = tm.sensed = 0, tm.sum = tm.mhz = tm.watts = 0;
        if (tm.device) {
            if (++tm.round == 4) LOG("[fsr-test] done: you can close the game\n");
        } else if (!tm.done && !getenv("SAVAGEWIND_FSR4_VARIANT")) {
            variant = variant_next();
            if (!variant && ++tm.round == 2) tm.done = true, LOG("[fsr-test] done: you can close the game\n");
        }
    }
}

static void test_mark(VkCommandBuffer cb, int which) {
    if (!tm.on) return;
    if (!which) vkCmdResetQueryPool(cb, tm.pool, 2 * tm.slot, 2);
    vkCmdWriteTimestamp(cb, which ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, tm.pool, 2 * tm.slot + which);
    tm.used[tm.slot] = true;
}

// The memory the DLL asks for. It carries on without some of it: refused the 64 bytes of one of its small host buffers it
// still reports a good context, and the next dispatch loses the device (tested; perhaps how #1749 ended in AMD's driver).
// A context made with an allocation that failed is not used (make_context).
static int alloc_failed;
static VkResult VKAPI_PTR allocate_memory(VkDevice dev, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a,
                                          VkDeviceMemory *out) {
    VkResult r = vkAllocateMemory(dev, ai, a, out);
    if (r != VK_SUCCESS && alloc_failed++ < 8)
        LOG("[fsr] AMD's library got no memory: %llu bytes of type %u: error %d\n", (unsigned long long)ai->allocationSize,
            ai->memoryTypeIndex, (int)r);
    if (r == VK_SUCCESS) fsr_passes_memory(ai);
    return r;
}

// AMD's drivers list their video memory again as "device coherent, uncached" types, after the normal ones (RX 6600:
// types 4 and 12). For a GPU-only image or buffer the DLL takes the last type offered (tested with such a list), so where
// the driver offers these, FSR's own images go into uncached memory: slow for the GPU (perhaps #1610), and not to be
// allocated by a device without deviceCoherentMemory. They are left out of what the DLL is told, as VMA leaves them
// out for the game's own memory (ffx_vk.cpp findMemoryTypeIndex: the same for the built-in FSR 3.1 and frame generation).
static uint32_t uncached_types;  // (a bit for each: fsr_api_probe)
static void cached_only(VkMemoryRequirements *r) {
    uint32_t left = r->memoryTypeBits & ~uncached_types;
    if (left == r->memoryTypeBits || !left) return;
    static bool logged;
    if (!logged) LOG("[fsr] AMD's library is not offered uncached video memory (types %#x of %#x)\n",
                     r->memoryTypeBits & uncached_types, r->memoryTypeBits);
    logged = true;
    r->memoryTypeBits = left;
}
static PFN_vkGetImageMemoryRequirements image_req;
static PFN_vkGetBufferMemoryRequirements buffer_req;
static PFN_vkGetImageMemoryRequirements2 image_req2;
static PFN_vkGetBufferMemoryRequirements2 buffer_req2;
static PFN_vkGetDeviceImageMemoryRequirements device_image_req;
static PFN_vkGetDeviceBufferMemoryRequirements device_buffer_req;
static void VKAPI_PTR image_reqs(VkDevice dev, VkImage i, VkMemoryRequirements *r) { image_req(dev, i, r), cached_only(r); }
static void VKAPI_PTR buffer_reqs(VkDevice dev, VkBuffer b, VkMemoryRequirements *r) { buffer_req(dev, b, r), cached_only(r); }
static void VKAPI_PTR image_reqs2(VkDevice dev, const VkImageMemoryRequirementsInfo2 *i, VkMemoryRequirements2 *r) {
    image_req2(dev, i, r), cached_only(&r->memoryRequirements);
}
static void VKAPI_PTR buffer_reqs2(VkDevice dev, const VkBufferMemoryRequirementsInfo2 *i, VkMemoryRequirements2 *r) {
    buffer_req2(dev, i, r), cached_only(&r->memoryRequirements);
}
static void VKAPI_PTR device_image_reqs(VkDevice dev, const VkDeviceImageMemoryRequirements *i, VkMemoryRequirements2 *r) {
    device_image_req(dev, i, r), cached_only(&r->memoryRequirements);
}
static void VKAPI_PTR device_buffer_reqs(VkDevice dev, const VkDeviceBufferMemoryRequirements *i, VkMemoryRequirements2 *r) {
    device_buffer_req(dev, i, r), cached_only(&r->memoryRequirements);
}
// name's function f, or ours around it
static PFN_vkVoidFunction memory_reqs(const char *name, PFN_vkVoidFunction f) {
#define REQ(fn, real, ours)                                                     \
    if (!strcmp(name, fn) || !strcmp(name, fn "KHR")) {                         \
        real = (decltype(real))f;                                               \
        return (PFN_vkVoidFunction)ours;                                        \
    }
    REQ("vkGetImageMemoryRequirements", image_req, image_reqs)
    REQ("vkGetBufferMemoryRequirements", buffer_req, buffer_reqs)
    REQ("vkGetImageMemoryRequirements2", image_req2, image_reqs2)
    REQ("vkGetBufferMemoryRequirements2", buffer_req2, buffer_reqs2)
    REQ("vkGetDeviceImageMemoryRequirements", device_image_req, device_image_reqs)
    REQ("vkGetDeviceBufferMemoryRequirements", device_buffer_req, device_buffer_reqs)
#undef REQ
    return f;
}

// The images and buffers the DLL has, and the barrier it is recording: for the log and for a crash inside the driver
// (#1798: the driver crashed in a barrier of a copy)
enum { OBJ_IMAGE = 1, OBJ_BUFFER = 2, OBJ_GONE = 4 };
static std::mutex objects_lock;
static std::unordered_map<uint64_t, int> objects;
static std::atomic<int> objects_live, objects_made;
static void object_made(uint64_t h, int kind) {
    std::lock_guard<std::mutex> l(objects_lock);
    objects[h] = kind, objects_live++, objects_made++;
}
static void object_gone(uint64_t h) {
    std::lock_guard<std::mutex> l(objects_lock);
    auto o = objects.find(h);
    if (o != objects.end() && !(o->second & OBJ_GONE)) o->second |= OBJ_GONE, objects_live--;
}
static VkResult VKAPI_PTR create_image(VkDevice dev, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out) {
    VkResult r = vkCreateImage(dev, ci, a, out);
    if (r == VK_SUCCESS) object_made((uint64_t)*out, OBJ_IMAGE);
    return r;
}
static VkResult VKAPI_PTR create_buffer(VkDevice dev, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *out) {
    VkResult r = vkCreateBuffer(dev, ci, a, out);
    if (r == VK_SUCCESS) object_made((uint64_t)*out, OBJ_BUFFER);
    return r;
}
static void VKAPI_PTR destroy_image(VkDevice dev, VkImage i, const VkAllocationCallbacks *a) {
    object_gone((uint64_t)i);
    vkDestroyImage(dev, i, a);
}
static void VKAPI_PTR destroy_buffer(VkDevice dev, VkBuffer b, const VkAllocationCallbacks *a) {
    object_gone((uint64_t)b);
    vkDestroyBuffer(dev, b, a);
}
static struct { uint32_t nb, ni; const VkBufferMemoryBarrier *b; const VkImageMemoryBarrier *i; } barrier_now;
static int barriers;  // (of this dispatch)
static void VKAPI_PTR pipeline_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags f,
                                       uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b,
                                       uint32_t ni, const VkImageMemoryBarrier *i) {
    barrier_now = {nb, ni, b, i}, barriers++;
    vkCmdPipelineBarrier(cb, src, dst, f, nm, m, nb, b, ni, i);
    barrier_now = {};
}
static PFN_vkVoidFunction watched(const char *name) {
    static const struct { const char *name; PFN_vkVoidFunction f; } t[] = {
        {"vkCreateImage", (PFN_vkVoidFunction)create_image},     {"vkCreateBuffer", (PFN_vkVoidFunction)create_buffer},
        {"vkDestroyImage", (PFN_vkVoidFunction)destroy_image},   {"vkDestroyBuffer", (PFN_vkVoidFunction)destroy_buffer},
        {"vkCmdPipelineBarrier", (PFN_vkVoidFunction)pipeline_barrier},
    };
    for (auto &e : t)
        if (!strcmp(e.name, name)) return e.f;
    return nullptr;
}

// The device functions handed to the DLL: an extension's KHR name this device was not made with is the core
// function it was promoted to (as fsr3.cpp's backend wants)
static PFN_vkVoidFunction VKAPI_PTR device_proc(VkDevice dev, const char *name) {
    if (PFN_vkVoidFunction p = fsr_passes_proc(name)) return p;
    PFN_vkVoidFunction f = vkGetDeviceProcAddr(dev, name);
    if (f && !strcmp(name, "vkCreateComputePipelines")) return (PFN_vkVoidFunction)compute_pipelines;
    if (f && !strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)allocate_memory;
    if (PFN_vkVoidFunction w = f ? watched(name) : nullptr) return w;
    size_t n = strlen(name);
    if (!f && n > 3 && n < 128 && !strcmp(name + n - 3, "KHR")) {
        char core[128];
        memcpy(core, name, n - 3);
        core[n - 3] = 0;
        f = vkGetDeviceProcAddr(dev, core);
    }
    return f && uncached_types ? memory_reqs(name, f) : f;
}
static VkDeviceContext dev_ctx;

extern "C" void fsr_api_probe(VkDevice dev, VkPhysicalDevice phys) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(phys, &p);
    amd_gpu = p.vendorID == 0x1002;
    if (!fsr_api_present()) {
        static bool said;
        if (amd_gpu && not_found[0] && !said) LOG("[fsr] no AMD FSR 4 library here: looked for %s\n", not_found), said = true;
        return;
    }
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if (mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_PROTECTED_BIT))
            uncached_types |= 1u << i;  // (and protected memory, noise for ordinary images: #1885)
    dev_ctx = {dev, phys, device_proc};
    ffxQueryDescGetVersions q = {};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    q.device = &dev_ctx;
    uint64_t count = 0;
    q.outputCount = &count;
    ffxReturnCode_t e = query(nullptr, &q.header);
    if (e != FFX_API_RETURN_OK || !count) {
        LOG("[fsr] AMD FSR API: no upscaler versions (error %u)\n", (unsigned)e);
        return;
    }
    if (count > 16) count = 16;
    uint64_t ids[16] = {};
    const char *names[16] = {};
    q.versionIds = ids;
    q.versionNames = names;
    e = query(nullptr, &q.header);
    if (e != FFX_API_RETURN_OK) {
        LOG("[fsr] AMD FSR API: version query failed (error %u)\n", (unsigned)e);
        return;
    }
    char list[256] = "";
    for (uint64_t i = 0; i < count; i++) {
        const char *s = names[i] ? names[i] : "?";
        snprintf(list + strlen(list), sizeof list - strlen(list), "%s%s", i ? ", " : "", s);
        // ("4.1.2", or a name with the number after a word: the first number is the major version)
        const char *d = s;
        while (*d && (*d < '0' || *d > '9')) d++;
        unsigned maj = 0, min = 0, pat = 0;
        sscanf(d, "%u.%u.%u", &maj, &min, &pat);
        int major = (int)maj;
        uint32_t key = (min & 0xffff) << 16 | (pat & 0xffff);
        if (major < 1 || major > 4 || (ver_have[major] && key <= ver_key[major])) continue;
        ver_id[major] = ids[i];
        ver_key[major] = key;
        snprintf(ver_name[major], sizeof ver_name[major], "%s", s);  // (a copy: AMD says the names may be overwritten)
        ver_have[major] = true;
    }
    answered = true;
    // FSR 4 runs on AMD Radeon graphics only
    if (ver_have[4] && !amd_gpu) ver_have[4] = false;
    LOG("[fsr] AMD FSR API: upscaler versions %s%s\n", list,
        ver_have[4] ? "" : amd_gpu ? " (no FSR 4 for this GPU)" : " (FSR 4: AMD Radeon only)");
}

extern "C" bool vk_api12(void);  // (device.c)
extern "C" bool fsr_api_has(int major) { return major >= 1 && major <= 4 && ver_have[major] && !vk_api12(); }
extern "C" bool fsr4_available(void) { return fsr_api_has(4); }
extern "C" int fsr4_state(void) {
    return fsr4_available() ? FSR4_OK : !amd_gpu ? FSR4_NOT_AMD : !answered ? FSR4_NO_LIBRARY : FSR4_NOT_OFFERED;
}
extern "C" bool fsr3_api_wanted(void) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_FSR3_API") && atoi(getenv("SAVAGEWIND_FSR3_API")) != 0;
    return on && fsr_api_has(3);
}

// The contexts, one for each size of the scene (#1798). FSR 4 takes any scene up to the size its context was made for, but
// a context whose scene changed size again and again crashed AMD's driver at the sixth change, in both reports that have
// the whole log (RX 9060 XT at 3840x2160, RX 7600 at 1920x1080), in a barrier of a copy: a frame at the same size as the
// last one copies nothing (#1610's list of its passes), so a change makes the library load something again. A shop's
// sell list changes the size twice, there and back. With a context for each of the two sizes no context sees a change,
// and none is made again on the way back, which stalled the game (#1595). A third size uses one that is large enough,
// for CTX_CHANGES changes at most, and then a new one takes the place of the one used longest ago.
// The Dynamic mode would get there in play: it takes CTX_DYNAMIC of those changes at most (size_ready), then moves
// between the two sizes that have a context until a loading screen, where the contexts are made again. Its contexts take
// any size up to the output's.
// FSR 3.1 needs none of this: 2000 changes of one 3.1.6 context made no image or copy. It keeps one context.
extern "C" void vk_wait_idle_for_contexts(void);  // (device.c)

#ifndef _WIN32
struct OwnImage { VkImage image; VkDeviceMemory mem; };
#endif
struct Size {
    uint32_t rw, rh, ow, oh;  // (the scene, the output)
    bool operator==(const Size &o) const { return rw == o.rw && rh == o.rh && ow == o.ow && oh == o.oh; }
    bool holds(const Size &o) const { return o.rw <= rw && o.rh <= rh && o.ow <= ow && o.oh <= oh; }
};
struct Context {
    ffxContext ffx;
    int id, major, variant;
    Size made, last;  // (the largest it takes, its last frame's)
    int changes;      // (of size since it was made)
    uint64_t used, dispatches;
#ifndef _WIN32
// Images of the context's own (fsr4-vk): the exposure, a 1x1 R32F of 1 (it takes no frame without one unless the context has auto exposure),
// and the scene as RGBA16F when the game's is a format fsr4-vk does not read (SDR: 10-bit)
    OwnImage exposure, colour;
    VkDevice dev;
    uint32_t colour_w, colour_h;
    bool exposure_filled, hdr;
    VkFormat format;
#endif
};
#define CTX_KEPT 2
#define CTX_CHANGES 4
#define CTX_DYNAMIC 2
static Context contexts[CTX_KEPT];
static bool limited(int major) { return major == 4; }
static uint64_t ctx_uses;

#ifndef _WIN32

static void own_free(VkDevice dev, OwnImage *o) {
    if (o->image) vkDestroyImage(dev, o->image, nullptr);
    if (o->mem) vkFreeMemory(dev, o->mem, nullptr);
    *o = {};
}

static bool own_make(const Fsr3Dispatch *d, VkFormat format, uint32_t w, uint32_t h, OwnImage *o) {
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D, ci.format = format, ci.extent = {w, h, 1}, ci.mipLevels = 1, ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT, ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (vkCreateImage(d->dev, &ci, nullptr, &o->image) != VK_SUCCESS) return false;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(d->dev, o->image, &mr);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(d->phys, &mp);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size, ai.memoryTypeIndex = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && ai.memoryTypeIndex == UINT32_MAX; i++)
        if ((mr.memoryTypeBits & 1u << i) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            ai.memoryTypeIndex = i;
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(d->dev, &ai, nullptr, &o->mem) != VK_SUCCESS ||
        vkBindImageMemory(d->dev, o->image, o->mem, 0) != VK_SUCCESS) {
        own_free(d->dev, o);
        return false;
    }
    return true;
}

static bool reads_colour(VkFormat f) {
    return f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
}
// HDR's scene is linear light past 1 in RGBA16F (docs/hdr.md): an HDR context with auto exposure, as an LDR one is told the colours stay within 0..1.
// SAVAGEWIND_FSR4_HDR=0: the LDR context with HDR too (testing)
static bool hdr_scene(VkFormat f) {
    static int on = -1;
    if (on < 0) on = !getenv("SAVAGEWIND_FSR4_HDR") || atoi(getenv("SAVAGEWIND_FSR4_HDR")) != 0;
    return on && f == VK_FORMAT_R16G16B16A16_SFLOAT;
}
#endif

static void context_free(Context *c) {
    if (!c->ffx) return;
    vk_wait_idle_for_contexts();
    destroy_context(&c->ffx, nullptr);
#ifndef _WIN32
    own_free(c->dev, &c->exposure);
    own_free(c->dev, &c->colour);
#endif
    *c = {};
}
extern "C" void fsr_api_destroy(void) {
    for (Context &c : contexts) context_free(&c);
}

// (the DLL's own messages: a line is logged once in a row, and at most 24 in a run)
static void message(uint32_t type, const wchar_t *msg) {
    static char last[512];
    static int logged;
    char buf[512];
#ifdef _WIN32
    snprintf(buf, sizeof buf, "%ls", msg);
#else
    size_t n = 0;  // (%ls stops at the first character the C locale has no bytes for)
    for (; msg && msg[n] && n < sizeof buf - 1; n++) buf[n] = msg[n] < 0x80 ? (char)msg[n] : '?';
    buf[n] = 0;
#endif
    if (!strcmp(buf, last) || logged >= 24) return;
    memcpy(last, buf, sizeof last);
    logged++;
    LOG("[fsr] %s: %s\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", buf);
}

extern "C" void vk_gpuprof_mark(VkCommandBuffer cb, const char *what);  // (exec.c)

// (testing switches, read once)
static bool env_on(const char *name) {
    const char *v = getenv(name);
    return v && atoi(v) != 0;
}
static bool linear_colour(void) { static int on = -1; if (on < 0) on = env_on("SAVAGEWIND_FSR4_LINEAR"); return on; }
static bool debug_view(void) { static int on = -1; if (on < 0) on = env_on("SAVAGEWIND_FSR3_VIEW"); return on; }

// (z: the largest scene and output the context takes)
static bool make_context(Context *c, const Fsr3Dispatch *d, int major, const Size &z) {
    context_free(c);
    const uint32_t rw = z.rw, rh = z.rh, ow = z.ow, oh = z.oh;
    const int made_before = objects_made;
    ffxCreateContextDescUpscale cd = {};
    cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    // (LDR input, low-resolution and jitter-free motion vectors, standard depth, as fsr3.cpp. FSR 4 is told the
    // colours are perceptual, sRGB-like: the scene is the game's finished, graded image; SAVAGEWIND_FSR4_LINEAR=1 does
    // not. SAVAGEWIND_FSR3_DEBUG=1: the DLL's checks of the inputs in the log; SAVAGEWIND_FSR3_VIEW=1: its debug view)
    cd.flags = env_on("SAVAGEWIND_FSR3_DEBUG") ? FFX_UPSCALE_ENABLE_DEBUG_CHECKING : 0;
    if (debug_view()) cd.flags |= FFX_UPSCALE_ENABLE_DEBUG_VISUALIZATION;
    if (major == 4 && !linear_colour()) cd.flags |= FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
#ifndef _WIN32
    bool hdr = hdr_scene(d->color.format);
    if (hdr) {
        cd.flags &= ~(uint32_t)FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
        cd.flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    }
#endif
    cd.maxRenderSize = {rw, rh};
    cd.maxUpscaleSize = {ow, oh};
    cd.fpMessage = message;
    dev_ctx = {d->dev, d->phys, device_proc};
    ffxCreateBackendVKDesc bd = {};
    bd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    bd.deviceContext = dev_ctx;
    ffxCreateContextDescUpscaleVersion vd = {};
    vd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    vd.version = FFX_UPSCALER_VERSION;
    ffxOverrideVersion ov = {};
    ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    ov.versionId = ver_id[major];
    cd.header.pNext = &bd.header;
    bd.header.pNext = &vd.header;
    // (FSR 3: the 3.1.6 asked for by id. FSR 4: no version asked for, so the DLL picks its newest, which may be a
    // driver's own newer build; AMD's docs: an override turns that choice off)
    if (major != 4) vd.header.pNext = &ov.header;
#ifndef _WIN32
    ffxCreateBackendVKDesc_DEPRECATED old_bd = {};
    old_bd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED;
    old_bd.vkDevice = d->dev, old_bd.vkPhysicalDevice = d->phys, old_bd.vkDeviceProcAddr = device_proc;
    (major != 4 ? ov.header.pNext : vd.header.pNext) = &old_bd.header;
#endif
    norobust_pipes = alloc_failed = 0;
    fsr_passes_context(variant == VAR_WAVE32 ? 32 : variant == VAR_WAVE64 ? 64 : 0);
    vk_pipelines_enter();  // (it makes its pipelines: device.c cache_gate)
    ffxReturnCode_t e = create_context(&c->ffx, &cd.header, nullptr);
    vk_pipelines_leave();
    if (e != FFX_API_RETURN_OK) {
        LOG("[fsr] FSR %s context %ux%u -> %ux%u: error %u\n", ver_name[major], rw, rh, ow, oh, (unsigned)e);
        c->ffx = nullptr;
        return false;
    }
    if (alloc_failed) {
        LOG("[fsr] FSR %s context %ux%u -> %ux%u: made without all its memory, not used\n", ver_name[major], rw, rh, ow, oh);
        context_free(c);
        return false;
    }
    ffxQueryGetProviderVersion pv = {};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    const char *got = query(&c->ffx, &pv.header) == FFX_API_RETURN_OK && pv.versionName ? pv.versionName : "?";
    static int ids;
    c->id = ++ids, c->major = major, c->variant = variant;
    if (norobust_pipes) LOG("[fsr] %d pipelines without bounds checks on buffers\n", norobust_pipes);
#ifndef _WIN32
    c->colour_w = d->color.width, c->colour_h = d->color.height;
    c->dev = d->dev, c->format = d->color.format, c->hdr = hdr;
    if ((!hdr && !own_make(d, VK_FORMAT_R32_SFLOAT, 1, 1, &c->exposure)) ||
        (!reads_colour(d->color.format) &&
         !own_make(d, VK_FORMAT_R16G16B16A16_SFLOAT, d->color.width, d->color.height, &c->colour))) {
        LOG("[fsr] FSR %s context: no memory for its exposure or colour image\n", ver_name[major]);
        context_free(c);
        return false;
    }
#endif
    c->made = c->last = z;
    int kept = 0;
    for (const Context &o : contexts) kept += o.ffx != nullptr;
    LOG("[fsr] AMD FSR API context %ux%u -> %ux%u (asked for %s, got %s): context %d, %d kept, %d images and buffers\n", rw, rh,
        ow, oh, major == 4 ? "the newest" : ver_name[major], got, c->id, kept, objects_made - made_before);
#ifndef _WIN32
    LOG("[fsr] fsr4-vk: %s colour%s\n", hdr ? "HDR, auto exposure," : "LDR, exposure 1,",
        c->colour.image ? " (copied to RGBA16F)" : "");
#endif
    return true;
}

// SWR's images are all left in VK_IMAGE_LAYOUT_GENERAL: the COMMON state, which the DLL transitions from and back to
static FfxApiResource resource(const Fsr3Image *m, bool uav, bool read_layout = false) {
    FfxApiResourceDescription rd = {};
    rd.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    rd.format = ffxApiGetSurfaceFormatVK(m->format);
    rd.width = m->width, rd.height = m->height, rd.depth = 1, rd.mipCount = 1;
    rd.flags = FFX_API_RESOURCE_FLAGS_NONE;
    rd.usage = uav ? FFX_API_RESOURCE_USAGE_UAV : FFX_API_RESOURCE_USAGE_READ_ONLY;
#ifdef _WIN32
    return ffxApiGetResourceVK((void *)m->image, rd, read_layout ? FFX_API_RESOURCE_STATE_COMPUTE_READ : FFX_API_RESOURCE_STATE_COMMON);
#else
    return ffxApiGetResourceVK((void *)m->image, rd, uav ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS
                                                         : FFX_API_RESOURCE_STATE_COMPUTE_READ);
#endif
}

// The context for a frame of size z (see contexts), NULL: none could be made
static Context *context_for(const Fsr3Dispatch *d, int major, const Size &z) {
    static bool no_room;  // (no memory for a second one: not tried again in this run)
    const bool dynamic = limited(major) && dynamic_res_active();
    const Size whole = {z.ow, z.oh, z.ow, z.oh}, make = dynamic && whole.holds(z) ? whole : z;
    for (Context &c : contexts) {  // (other pipelines or another version: every context made again)
        bool other = c.major != major || ((variant ^ c.variant) & ~VAR_READ_LAYOUT);
#ifndef _WIN32
        other |= c.format != d->color.format;  // (HDR turned on or off)
#endif
        if (c.ffx && (other || (dynamic && !c.made.holds(make)))) context_free(&c);
    }
    for (Context &c : contexts)  // (the Dynamic mode always gets to a second size: both contexts now, not in play)
        if (dynamic && !no_room && !c.ffx && !make_context(&c, d, major, make)) no_room = true;
    Context *spare = nullptr, *fits = nullptr, *oldest = nullptr;
    for (Context &c : contexts) {
        if (!c.ffx) { spare = &c; continue; }
        if (c.last == z || (!limited(major) && c.made.holds(z))) return &c;
        if (!oldest || c.used < oldest->used) oldest = &c;
        bool ok = c.made.holds(z) && c.changes < CTX_CHANGES;
        if (ok && (!fits || c.used < fits->used)) fits = &c;
    }
    if (no_room && oldest) spare = nullptr;
    if (!spare && fits) return fits;
    Context *c = !limited(major) ? &contexts[0] : spare ? spare : oldest;
    if (make_context(c, d, major, make)) return c;
    bool others = false;
    for (Context &o : contexts) others |= o.ffx != nullptr;
    if (!others) return nullptr;
    LOG("[fsr] FSR %s: trying again without the other context\n", ver_name[major]);
    no_room = true;
    fsr_api_destroy();
    return make_context(c, d, major, make) ? c : nullptr;
}

// For the Dynamic mode (output_scale.c dynamic_res_size_ok, the translating thread; the contexts are the recorder's): a
// copy of what the contexts hold after the last dispatch, and whether a scene `ratio` times as large as that frame's
// needs neither a new context nor one of the changes kept for the shops
static std::mutex ready_mutex;
static struct { int n, cur; Size last[CTX_KEPT], made[CTX_KEPT]; int changes[CTX_KEPT]; uint64_t used[CTX_KEPT]; } ready;
static void ready_note(const Context *cur) {
    std::lock_guard<std::mutex> l(ready_mutex);
    ready.n = 0;
    for (const Context &c : contexts) {
        if (!c.ffx) continue;
        int i = ready.n++;
        if (&c == cur) ready.cur = i;
        ready.last[i] = c.last, ready.made[i] = c.made, ready.changes[i] = c.changes, ready.used[i] = c.used;
    }
}
static bool size_ready(double ratio) {
    if (!rt_fsr4()) return true;
    std::lock_guard<std::mutex> l(ready_mutex);
    if (!ready.n) return true;
    const Size &now = ready.last[ready.cur];
    const double w = now.rw * ratio, h = now.rh * ratio;
    int old = 0;
    for (int i = 0; i < ready.n; i++) {
        const Size &o = ready.last[i];
        if (o.ow == now.ow && o.oh == now.oh && fabs(o.rw - w) < 3 && fabs(o.rh - h) < 3) return true;
        if (ready.used[i] < ready.used[old]) old = i;
    }
    const Size &m = ready.made[old];
    return ready.changes[old] < CTX_DYNAMIC && w < m.rw + 3 && h < m.rh + 3;  // (ratio: from rounded sizes)
}

// The images in the log at each change
static VkImage in_last[5];
static void note_inputs(const Fsr3Dispatch *d, int major, const Context *c, bool reset) {
    const VkImage now[5] = {d->color.image, d->depth.image, d->motion.image, d->reactive.image, d->output.image};
    static int id, logged;
    if (id == c->id && !memcmp(now, in_last, sizeof in_last)) return;
    id = c->id;
    memcpy(in_last, now, sizeof in_last);
    if (logged++ < 100)
        LOG("[fsr] FSR %s images %ux%u -> %ux%u%s: colour %llx, depth %llx, vectors %llx, reactive %llx, output %llx; context %d, "
            "size changes %d, the library has %d images and buffers (%d made)\n",
            ver_name[major], d->color.width, d->color.height, d->output.width, d->output.height, reset ? " (reset)" : "",
            (unsigned long long)(uintptr_t)now[0], (unsigned long long)(uintptr_t)now[1], (unsigned long long)(uintptr_t)now[2],
            (unsigned long long)(uintptr_t)now[3], (unsigned long long)(uintptr_t)now[4], c->id, c->changes, (int)objects_live,
            (int)objects_made);
}

// For a crash inside the dispatch (rt_crash_note): the context and the barrier the library was recording. No lock: the
// process is going down.
static const Context *crash_ctx;
static const char *handle_name(uint64_t h) {
    static const char *const ours[5] = {"our colour", "our depth", "our vectors", "our reactive mask", "our output"};
    for (int i = 0; i < 5; i++)
        if ((uint64_t)in_last[i] == h) return ours[i];
    if (!h) return "none";
    auto o = objects.find(h);
    return o == objects.end() ? "unknown" : o->second & OBJ_GONE ? "the library's, destroyed" : "the library's";
}
static void crash_note(void) {
    const Context *c = crash_ctx;
    if (!c) return;
    fprintf(stderr, "in AMD's FSR %s: context %d (%ux%u -> %ux%u), frame %llu of it at %ux%u -> %ux%u, size changes %d, %d barriers "
            "before, %d images and buffers (%d made)\n", ver_name[c->major], c->id, c->made.rw, c->made.rh, c->made.ow, c->made.oh,
            (unsigned long long)c->dispatches, c->last.rw, c->last.rh, c->last.ow, c->last.oh, c->changes,
            barriers - (barrier_now.nb || barrier_now.ni), (int)objects_live, (int)objects_made);
    for (uint32_t i = 0; i < barrier_now.nb && i < 16; i++)
        fprintf(stderr, "  in vkCmdPipelineBarrier: buffer %llx, %s\n", (unsigned long long)barrier_now.b[i].buffer,
                handle_name((uint64_t)barrier_now.b[i].buffer));
    for (uint32_t i = 0; i < barrier_now.ni && i < 16; i++)
        fprintf(stderr, "  in vkCmdPipelineBarrier: image %llx, %s, layout %d to %d\n", (unsigned long long)barrier_now.i[i].image,
                handle_name((uint64_t)barrier_now.i[i].image), (int)barrier_now.i[i].oldLayout, (int)barrier_now.i[i].newLayout);
}

static bool failed[5];  // (a version that failed once is not tried again this run)
extern "C" bool fsr_api_usable(int major) { return fsr_api_has(major) && !failed[major]; }

extern "C" bool fsr_api_dispatch(const Fsr3Dispatch *d, int major) {
    if (!fsr_api_usable(major)) return false;
#ifndef _WIN32
    // (a 10-bit integer scene cannot be copied to float by a blit: the built-in FSR 3.1 takes it)
    if (!reads_colour(d->color.format) && d->color.format != VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
        LOG("[fsr] FSR %s: no path for the scene's format %d\n", ver_name[major], (int)d->color.format);
        failed[major] = true;
        return false;
    }
#endif
    test_begin(d);
    const Size z = {d->color.width, d->color.height, d->output.width, d->output.height};
    if (dynamic_res_loading && limited(major) && dynamic_res_active()) {  // (behind a loading screen)
        dynamic_res_loading = false;
        bool worn = false;
        for (const Context &o : contexts) worn |= o.changes >= CTX_DYNAMIC;
        if (worn) fsr_api_destroy();
    }
    Context *c = context_for(d, major, z);
    if (!c) {
        failed[major] = true;
        return false;
    }
    // (another context than the last frame's, or another size: its history does not line up with this frame)
    static int last_id;
    const bool fresh = c->id != last_id || !(c->last == z);
    if (!(c->last == z)) c->last = z, c->changes++;
    last_id = c->id, c->used = ++ctx_uses, c->dispatches++;
    if (fresh && limited(major)) dynamic_res_size_ok = size_ready, ready_note(c);
    ffxDispatchDescUpscale dd = {};
    dd.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dd.commandList = (void *)d->cb;
    bool rl = false;
#ifdef _WIN32
    rl = (variant & VAR_READ_LAYOUT) != 0;
    const VkImage in[4] = {d->color.image, d->depth.image, d->motion.image, d->reactive.image};
    if (rl) for (VkImage im : in) layout(d->cb, im, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
#endif
    dd.color = resource(&d->color, false, rl);
#ifndef _WIN32
    const VkImageLayout G = VK_IMAGE_LAYOUT_GENERAL, R = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        T = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (c->colour.image && (c->colour_w != d->color.width || c->colour_h != d->color.height)) {  // (of the scene's size)
        vk_wait_idle_for_contexts();
        own_free(c->dev, &c->colour);
        c->colour_w = d->color.width, c->colour_h = d->color.height;
        if (!own_make(d, VK_FORMAT_R16G16B16A16_SFLOAT, c->colour_w, c->colour_h, &c->colour)) {
            LOG("[fsr] FSR %s: no memory for its colour image\n", ver_name[major]);
            failed[major] = true;
            return false;
        }
    }
    if (c->colour.image) {
        Fsr3Image f = {c->colour.image, VK_FORMAT_R16G16B16A16_SFLOAT, d->color.width, d->color.height};
        VkImageBlit blit = {};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = blit.dstOffsets[1] = {(int32_t)f.width, (int32_t)f.height, 1};
        layout(d->cb, f.image, VK_IMAGE_LAYOUT_UNDEFINED, T);
        vkCmdBlitImage(d->cb, d->color.image, G, f.image, T, 1, &blit, VK_FILTER_NEAREST);
        layout(d->cb, f.image, T, R);
        dd.color = resource(&f, false);
    } else {
        layout(d->cb, d->color.image, G, R);
    }
    if (c->exposure.image) {
        if (!c->exposure_filled) {
            const VkClearColorValue one = {{1.0f, 0.0f, 0.0f, 0.0f}};
            layout(d->cb, c->exposure.image, VK_IMAGE_LAYOUT_UNDEFINED, T);
            vkCmdClearColorImage(d->cb, c->exposure.image, T, &one, 1, &whole);
            layout(d->cb, c->exposure.image, T, R);
            c->exposure_filled = true;
        }
        Fsr3Image x = {c->exposure.image, VK_FORMAT_R32_SFLOAT, 1, 1};
        dd.exposure = resource(&x, false);
    }
    layout(d->cb, d->depth.image, G, R);
    layout(d->cb, d->motion.image, G, R);
    layout(d->cb, d->reactive.image, G, R);
#endif
    dd.depth = resource(&d->depth, false, rl);
    dd.motionVectors = resource(&d->motion, false, rl);
    dd.reactive = resource(&d->reactive, false, rl);
    dd.output = resource(&d->output, true);
    dd.jitterOffset = {d->jitter[0], d->jitter[1]};
    dd.motionVectorScale = {d->motion_scale[0], d->motion_scale[1]};
    dd.renderSize = {d->color.width, d->color.height};
    dd.upscaleSize = {d->output.width, d->output.height};
    dd.enableSharpening = d->sharpness > 0;
    dd.sharpness = d->sharpness;
    dd.frameTimeDelta = d->dt_ms;
    dd.preExposure = 1.0f;
    dd.reset = d->reset || fresh;
    dd.cameraNear = d->near_;
    dd.cameraFar = d->far_;
    dd.cameraFovAngleVertical = d->fov_y;
    dd.viewSpaceToMetersFactor = 1.0f;  // (BOTW's units are meters)
    if (major == 4 && !linear_colour()) dd.flags |= FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
#ifndef _WIN32
    if (c->hdr) dd.flags &= ~(uint32_t)FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
#endif
    if (debug_view()) dd.flags |= FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW;
    note_inputs(d, major, c, dd.reset);
    vk_gpuprof_mark(d->cb, major == 4 ? "AMD FSR 4 upscale" : "AMD FSR API upscale");  // (SAVAGEWIND_GPUPROF_AT)
    test_mark(d->cb, 0);
    fsr_passes_begin(d->cb, tm.frames > FSR4_TEST_SKIP);
    void (*const note)(void) = rt_crash_note;
    crash_ctx = c, barriers = 0, rt_crash_note = crash_note;
    ffxReturnCode_t e = dispatch(&c->ffx, &dd.header);
    crash_ctx = nullptr, rt_crash_note = note;
    fsr_passes_end();
    test_mark(d->cb, 1);
#ifdef _WIN32
    if (rl) for (VkImage im : in) layout(d->cb, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
#endif
#ifndef _WIN32
    if (!c->colour.image) layout(d->cb, d->color.image, R, G);
    layout(d->cb, d->depth.image, R, G);
    layout(d->cb, d->motion.image, R, G);
    layout(d->cb, d->reactive.image, R, G);
#endif
    vk_gpuprof_mark(d->cb, "after the AMD FSR API upscale");
    if (e != FFX_API_RETURN_OK) {
        static int logged;
        if (logged++ < 8) LOG("[fsr] FSR %s dispatch: error %u\n", ver_name[major], (unsigned)e);
        failed[major] = true;
        return false;
    }
    return true;
}
