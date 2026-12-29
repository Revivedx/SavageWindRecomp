// Global memory of the Vulkan command executor: the guest heap's import and copies, the ranges shaders store to,
// the heap copy used for vertex/index fetches, and the ranges copied for the HUD's global memory reads (exec.c).
#include <SDL3/SDL.h>
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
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
#include "shaders.h"
#include "vk.h"
#include "exec/internal.h"
#include "exec_feedback.h"
#include "bloom_scale.h"
#include "exec_copy.h"
#include "vram.h"
#include "fsr3.h"
#include "fsr_api.h"
#include "mvec.h"
#include "raytrace.h"
#include "xess.h"
#include "../output_scale.h"
#include "record.h"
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
#include "../../services/fs_layout.h"
#include "../../perfcount.h"

// (a dispatch's constant buffers, copied: gsnap_cs_prepare) the address the compute shader is given for each, 0: its
// own; and the buffer the copies are in
ExecGsnapCs gsnap_cs;

// Global memory (shader LDG/STG, maxwell_gmem_base = HEAP_BASE): on Windows, sparse-bind the guest pages the GPU uses,
// imported with VK_EXT_external_memory_host; other paths retain the whole-heap import. GPU writes land in guest
// memory. SAVAGEWIND_VK_NO_GMEM=1: no import, reads return zero.
VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
// (gmem_two_imports, exec.c vk_translator_setup) the heap past maxwell_gmem_split_at, an import of its own; gmem_buf ends there
bool gmem_two_imports;
static VkBuffer gmem_buf_hi;
static VkDeviceMemory gmem_mem_hi;
// MoltenVK keeps an index position in 32 bits. Past 4 GB an indexed draw reads the start of the buffer and the
// mesh never appears (#1832). This is the same bytes imported again, based at 4 GB, so the position fits.
static VkBuffer gmem_buf_idx;
static VkDeviceMemory gmem_mem_idx;
#define GMEM_INDEX_HI (4ull << 30)
uint64_t gmem_size;
bool gmem_sparse;
#define GMEM_SPARSE_PAGE_SIZE 0x10000ull
// Imported 2 MB at a time (what the game has not touched of them committed too). 64 KB pieces, as the game touches them,
// were 7000 imports and 3300 binds three minutes into the open world, past the 4096 allocations a driver may stop at
// (maxMemoryAllocationCount): an Iris Xe with 8 GB lost the device (#1644).
// And only the pieces the GPU reads or writes in place: vertices and indices, constant buffers stores went to, and the
// storage buffers of shaders with global memory. Every piece the game had touched was imported before, its textures,
// archives and sound with them, for good: 2106 MB of the 3937 MB an Iris Xe with 8 GB of RAM shares with Windows, and
// after a quarter of an hour the device was lost (#1644). A piece unused for GMEM_SPARSE_IDLE frames is let go when
// video memory runs short (vk_gmem_sparse_trim), and imported again when next asked for.
#define GMEM_SPARSE_CHUNK_SIZE (2ull << 20)
#define GMEM_SPARSE_CHUNKS ((HEAP_MAX_LARGEST + GMEM_SPARSE_CHUNK_SIZE - 1) / GMEM_SPARSE_CHUNK_SIZE)  // (room for the largest heap)
#define GMEM_SPARSE_IDLE 600
#define GMEM_SPARSE_PAST 0x10000ull  // (shaders read past a storage buffer's size: gsnap_info)
static struct {
    VkDeviceMemory mem;  // the import, or null: not resident
    uint64_t used;       // the frame it was last asked for
    bool drop;           // to be let go at the next submission, if still unused
    uint32_t here, need, held;  // (g_vk.heap_mirror) a bit per 64 KB: has memory of its own, read by this list, copied there
    VmaAllocation *part;        // ... that memory, at the first 64 KB of each run
} gmem_chunk[GMEM_SPARSE_CHUNKS];
#define GMEM_PARTS ((uint32_t)(GMEM_SPARSE_CHUNK_SIZE / GMEM_SPARSE_PAGE_SIZE))
static struct { VkDeviceMemory mem; VmaAllocation *part; uint32_t here; uint64_t seq; } gmem_sparse_dead[GMEM_SPARSE_CHUNKS];  // unbound, freed past that bind
static uint32_t gmem_sparse_ndead;

#ifdef _WIN32
static uint32_t gmem_sparse_nnew, gmem_sparse_ndrop, gmem_sparse_nmem;
static uint64_t gmem_sparse_retry;  // an import failed: no other before this frame
// (gmem_sparse_nnew of them) imported, or given memory of its own, to be bound before the next submission
static struct { uint32_t c, at, n; VkDeviceMemory mem; VkDeviceSize off; } gmem_sparse_new[4096];  // (n 64 KB of piece c from at)
static bool gmem_sparse_want(uint64_t addr, uint64_t end);
static bool gmem_sparse_bind(void);
static uint64_t gmem_sparse_drop(uint64_t bytes, uint64_t idle);
#endif
static void gmem_piece_free(VkDeviceMemory mem, VmaAllocation *part) {
    if (mem) vkFreeMemory(g_vk.dev, mem, NULL);
    for (uint32_t i = 0; part && i < GMEM_PARTS; i++)
        if (part[i]) vmaFreeMemory(g_vk.vma, part[i]);
    free(part);
}

// (maxwell_gmem_bda) the heap's memory has to be allocated with a device address
static const void *gmem_alloc_chain(VkMemoryAllocateFlagsInfo *f, const void *next) {
    if (!maxwell_gmem_bda) return next;
    *f = (VkMemoryAllocateFlagsInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = next,
                                     .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    return f;
}

static void gmem_import_free(void) {
    VkBuffer b[3] = {gmem_buf, gmem_buf_hi, gmem_buf_idx};
    VkDeviceMemory m[3] = {gmem_mem, gmem_mem_hi, gmem_mem_idx};
    for (int i = 0; i < 3; i++) {
        if (b[i]) vkDestroyBuffer(g_vk.dev, b[i], NULL);
        if (m[i]) vkFreeMemory(g_vk.dev, m[i], NULL);
    }
    gmem_buf = gmem_buf_hi = gmem_buf_idx = VK_NULL_HANDLE;
    gmem_mem = gmem_mem_hi = gmem_mem_idx = VK_NULL_HANDLE;
}

// [at, at + size) of the heap as a buffer of its own
static bool gmem_import_piece(uint64_t at, uint64_t size, uint32_t memory_type, VkBuffer *out_buf, VkDeviceMemory *out_mem) {
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            .pHostPointer = (void *)(uintptr_t)(HEAP_BASE + at)};
#ifdef VK_EXT_memory_priority
    VkMemoryPriorityAllocateInfoEXT priority = {.sType = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT,
                                                .priority = 0.1f};
    if (g_vk.memory_priority) imp.pNext = &priority;
#endif
    VkMemoryAllocateFlagsInfo af;
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = gmem_alloc_chain(&af, &imp), .allocationSize = size,
                               .memoryTypeIndex = memory_type};
    VkDeviceMemory mem;
    VkResult alloc_result = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (alloc_result != VK_SUCCESS) {
        LOG("[vk] guest heap import allocation failed (%d)\n", alloc_result);
        return false;
    }
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | (maxwell_gmem_bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0)};
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) { vkFreeMemory(g_vk.dev, mem, NULL); return false; }
    vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    *out_buf = buf;
    *out_mem = mem;
    return true;
}

static bool gmem_import(uint64_t size) {
    const char *fail = getenv("SAVAGEWIND_TEST_SPARSE_FAIL");  // (tests: =2, a GPU that can't share the whole heap either)
    if (fail && atoi(fail) == 2) { LOG("[vk] guest heap import: SAVAGEWIND_TEST_SPARSE_FAIL=2\n"); return false; }
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)HEAP_BASE, &mp) != VK_SUCCESS ||
        !mp.memoryTypeBits)
        return false;
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &memory);
    uint32_t memory_type = (uint32_t)__builtin_ctz(mp.memoryTypeBits);
    uint64_t lo = gmem_two_imports && size > maxwell_gmem_split_at ? maxwell_gmem_split_at : size;
    VkBuffer buf, buf_hi = VK_NULL_HANDLE;
    VkDeviceMemory mem, mem_hi = VK_NULL_HANDLE;
    if (!gmem_import_piece(0, lo, memory_type, &buf, &mem)) return false;
    if (lo < size && !gmem_import_piece(lo, size - lo, memory_type, &buf_hi, &mem_hi)) {
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        vkFreeMemory(g_vk.dev, mem, NULL);
        return false;
    }
    VkMemoryPropertyFlags chosen_flags = memory.memoryTypes[memory_type].propertyFlags;
    uint32_t chosen_heap = memory.memoryTypes[memory_type].heapIndex;
    LOG("[vk] guest heap memory type %u on heap %u (%llu MB, flags %#x)%s\n",
        memory_type, chosen_heap, (unsigned long long)(memory.memoryHeaps[chosen_heap].size >> 20), chosen_flags,
        (chosen_flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? "" : " (non-device-local preferred)");
    if (gmem_buf) {  // the heap grew: the old import may still be in use by submitted work
        vk_wait_seq(submit_seq);
        vk_dyn_forget();  // (a new buffer may get the old handle: nothing recorded may be taken as still bound)
        setc_gen++;
        gmem_import_free();
    }
    gmem_buf = buf, gmem_buf_hi = buf_hi;
    gmem_mem = mem, gmem_mem_hi = mem_hi;
    gmem_size = size;
    LOG("[vk] guest heap imported for shader global memory: %llu MB%s%s\n", (unsigned long long)(size >> 20),
        buf_hi ? " in two pieces" : "", g_vk.memory_priority ? " (low memory priority)" : "");
    // The two-import heap already rebases fetches past its split, and that split stays under 4 GB. One import of a
    // grown heap does not: index binds past 4 GB draw nothing (MoltenVK 1.4.2, #1832). A failed view copies instead.
    if (g_vk.moltenvk && !buf_hi && size > GMEM_INDEX_HI) {
        if (!gmem_import_piece(GMEM_INDEX_HI, size - GMEM_INDEX_HI, memory_type, &gmem_buf_idx, &gmem_mem_idx))
            LOG("[vk] index buffer view past 4 GB: import failed, those meshes will be copied\n");
        else
            LOG("[vk] index buffer view past 4 GB: %llu MB based at 4096 MB\n",
                (unsigned long long)((size - GMEM_INDEX_HI) >> 20));
    }
    return true;
}

// (#1884) RADV keeps what is left of a vertex buffer after its offset in 32 bits. In a heap past 4 GB the one mesh that lies
// across the point 4 GB before its end would lose its last vertices (they read as zero). True: copy that stream instead.
bool gmem_vertex_cut(VkBuffer buf, VkDeviceSize off, uint64_t size) {
    if (!g_vk.radv || buf != gmem_buf || gmem_buf_hi || gmem_size <= 4ull << 30) return false;
    uint64_t left = gmem_size - off;
    return left >> 32 && (uint32_t)left < size;
}

// An in-place index fetch that reaches past 4 GB (size: its bytes). False: copy the indices instead, also for the one
// mesh across the mark. Other drivers take a 64-bit offset, and copying every mesh past 4 GB would cost them.
bool gmem_index_hi(VkBuffer *buf, VkDeviceSize *off, uint64_t size) {
    if (!g_vk.moltenvk || *off + size <= GMEM_INDEX_HI || *buf != gmem_buf) return true;
    if (!gmem_buf_idx || *off < GMEM_INDEX_HI || *off - GMEM_INDEX_HI >= gmem_size - GMEM_INDEX_HI) return false;
    *buf = gmem_buf_idx;
    *off -= GMEM_INDEX_HI;
    static bool logged;
    if (!logged) {
        logged = true;
        LOG("[vk] an index buffer past 4 GB was bound through the high view\n");
    }
    return true;
}

static bool gmem_sparse_create(uint64_t size) {
#ifdef _WIN32
    // (by address, the default past the storage buffer limit: the Iris Xe's 1023 MB, #1644. Both the buffer and the
    // memory bound to it say so, as the whole-heap import does; without it the address was never valid to read through)
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                     VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                     VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                     (maxwell_gmem_bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0);
    if (getenv("SAVAGEWIND_TEST_SPARSE_FAIL")) {  // (tests: a GPU that can't)
        LOG("[vk] sparse guest heap: SAVAGEWIND_TEST_SPARSE_FAIL\n");
        return false;
    }
    bool mirror = g_vk.heap_mirror;
    if (!mirror && !plat_guest_sparse_heap_enabled()) return false;
    if (mirror && plat_any_written(HEAP_BASE, 4096) < 0) {
        LOG("[vk] the game's memory copied for the GPU: no write watch here\n");
        return false;
    }
    // (strict: a read of a part with no memory gives zero, not whatever. Intel's Gen9 (HD 530, UHD 6xx) lacks it: auto then
    // turned the sparse heap off and shared the whole heap, 3142 MB of the 4026 a PC with 8 GB allows, #1554. The copy gives
    // memory to all a list reads before it goes, so only what found no room reads whatever there: it isn't asked for)
    if (!g_vk.sparse_buffer || !g_vk.sparse_queue || (!mirror && (!g_vk.sparse_nonresident_strict || !g_vk.sparse_host_import))) {
        LOG("[vk] sparse guest heap incompatible with GPU: \n sparse buffer %s\n sparse queue %s\n strict nonresident access %s\n host import %s\n",
            g_vk.sparse_buffer ? "available" : "unavailable",
            g_vk.sparse_queue ? "available" : "unavailable",
            g_vk.sparse_nonresident_strict ? "available" : "unavailable",
            g_vk.sparse_host_import ? "available" : "unavailable");
        return false;
    }
    VkPhysicalDeviceExternalBufferInfo ext_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
        .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT,
        .usage = usage,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkExternalBufferProperties ext_props = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    if (!mirror) vkGetPhysicalDeviceExternalBufferProperties(g_vk.phys, &ext_info, &ext_props);
    if (!mirror && !(ext_props.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) {
        LOG("[vk] sparse guest heap external host import unsupported for full buffer usage\n");
        return false;
    }
    if (!gmem_sparse_timeline) {
        VkSemaphoreTypeCreateInfo type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                          .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
                                          .initialValue = 0};
        VkSemaphoreCreateInfo semaphore = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                           .pNext = &type};
        VkResult sr = vkCreateSemaphore(g_vk.dev, &semaphore, NULL, &gmem_sparse_timeline);
        if (sr != VK_SUCCESS) {
            LOG("[vk] sparse guest heap timeline creation failed (%d)\n", sr);
            return false;
        }
    }
    VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = mirror ? NULL : &external,
        .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT,
        .size = HEAP_MAX,
        .usage = usage};
    VkBuffer buf = VK_NULL_HANDLE;
    VkResult r = vkCreateBuffer(g_vk.dev, &bi, NULL, &buf);
    if (r != VK_SUCCESS) {
        LOG("[vk] sparse guest heap buffer creation failed (%d)\n", r);
        return false;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk.dev, buf, &req);
    if (req.alignment != 0x10000 || req.size < HEAP_MAX) {
        LOG("[vk] sparse guest heap alignment/size unsupported (%llu/%llu)\n",
            (unsigned long long)req.alignment, (unsigned long long)req.size);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        return false;
    }
    gmem_buf = buf;
    gmem_size = size;
    gmem_sparse = true;
    LOG("[vk] sparse guest heap buffer created: %llu MB virtual, %llu KiB binding alignment\n",
        (unsigned long long)(HEAP_MAX >> 20), (unsigned long long)(req.alignment >> 10));
    if (!gmem_sparse_want(HEAP_BASE, HEAP_BASE + 1) || !gmem_sparse_bind()) {  // (the first piece: whether it works here)
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_size = 0;
        gmem_sparse = false;
        return false;
    }
    return true;
#else
    (void)size;
    return false;
#endif
}

#ifdef _WIN32
static bool gmem_sparse_import_range(uint64_t offset, uint64_t bytes, VkDeviceMemory *out_mem) {
    uint64_t address = HEAP_BASE + offset;
    if (!bytes || (offset % GMEM_SPARSE_PAGE_SIZE) || (bytes % GMEM_SPARSE_PAGE_SIZE) ||
        offset > gmem_size || bytes > gmem_size - offset) return false;
    if (!plat_guest_commit_sparse_range(address, bytes)) {
        LOG("[vk] sparse guest heap could not commit GPU backing window %#llx+%#llx\n",
            (unsigned long long)address, (unsigned long long)bytes);
        return false;
    }
    static bool cache_ready;
    static PFN_vkGetMemoryHostPointerPropertiesEXT get_host_props;
    static VkMemoryRequirements req;
    static VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_props;
    static VkPhysicalDeviceMemoryProperties memory;
    if (!cache_ready) {
        get_host_props = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
        vkGetBufferMemoryRequirements(g_vk.dev, gmem_buf, &req);
        host_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &host_props};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &props);
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &memory);
        if (!get_host_props || !host_props.minImportedHostPointerAlignment) {
            LOG("[vk] sparse guest heap host-import properties unavailable\n");
            return false;
        }
        cache_ready = true;
    }
    void *host = (void *)(uintptr_t)address;
    VkMemoryHostPointerPropertiesEXT host_memory = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (((uintptr_t)host % host_props.minImportedHostPointerAlignment) != 0 ||
        get_host_props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &host_memory) != VK_SUCCESS) {
        LOG("[vk] sparse guest heap host pointer query failed at %#llx\n", (unsigned long long)address);
        return false;
    }
    uint32_t type = UINT32_MAX;
    uint32_t compatible = req.memoryTypeBits & host_memory.memoryTypeBits;
    int best_score = -1;
    for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
        if (!(compatible & (1u << i))) continue;
        VkMemoryPropertyFlags flags = memory.memoryTypes[i].propertyFlags;
        int score = (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? 0 : 4;
        if (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) score += 2;
        if (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) score++;
        if (score > best_score) {
            best_score = score;
            type = i;
        }
    }
    if (type == UINT32_MAX) {
        LOG("[vk] sparse guest heap has no compatible memory type at %#llx\n", (unsigned long long)address);
        return false;
    }
    VkImportMemoryHostPointerInfoEXT import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = host};
    VkMemoryAllocateFlagsInfo af;
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                               .pNext = gmem_alloc_chain(&af, &import),
                               .allocationSize = bytes,
                               .memoryTypeIndex = type};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult r = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) {
        LOG("[vk] sparse guest heap import failed for %llu MiB (%d)\n",
            (unsigned long long)(bytes >> 20), r);
        return false;
    }
    *out_mem = mem;
    return true;
}

// ---- (g_vk.heap_mirror, device.c) the pieces in video memory, kept as the game's memory is
// For a card of its own in a PC whose shared memory can't hold the whole heap beside the rest (8 GB of RAM: Windows
// shares 3947 MB): the import is 3120 MB of RAM held for the GPU, and an RTX 4050's driver blocked 10 and 20 s on the
// first submission that used it, then lost the device (#1697). NVIDIA's driver puts only video memory behind a sparse
// buffer, so the pieces the GPU uses are that, at the same place in the same buffer: the shaders are the same. Before
// each submission what its list reads of them is copied over, 64 KB at a time the first time, then the pages the CPU
// wrote since (Windows' write watch). It takes the place of the heap copy (hc_*), which copies out of the import.
static uint32_t gmem_mirror_list[GMEM_SPARSE_CHUNKS], gmem_mirror_n;  // the pieces this list reads
static uint32_t gmem_parts;  // how many 64 KB in all
static uint64_t gmem_sparse_mb(void) {  // what the pieces take of the GPU's memory
    return (g_vk.heap_mirror ? gmem_parts * GMEM_SPARSE_PAGE_SIZE : gmem_sparse_nmem * GMEM_SPARSE_CHUNK_SIZE) >> 20;
}

// Memory for the 64 KB parts of piece c in `want` that have none (by 2 MB, as the import goes, four times as much was
// taken as was read).
static bool gmem_mirror_alloc(uint32_t c, uint32_t want) {
    static VmaPool pool;
    static VkMemoryAllocateFlagsInfo af;  // (the pool keeps the pointer)
    static VkMemoryRequirements req;
    VmaAllocationCreateInfo ci = {.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
    if (!pool) {
        vkGetBufferMemoryRequirements(g_vk.dev, gmem_buf, &req);
        VmaPoolCreateInfo pi = {.blockSize = 16ull << 20, .priority = 0.5f, .pMemoryAllocateNext = (void *)gmem_alloc_chain(&af, NULL)};
        if (vmaFindMemoryTypeIndex(g_vk.vma, req.memoryTypeBits, &ci, &pi.memoryTypeIndex) != VK_SUCCESS ||
            vmaCreatePool(g_vk.vma, &pi, &pool) != VK_SUCCESS) {
            pool = VK_NULL_HANDLE;
            LOG("[vk] the game's memory copied for the GPU: no memory pool\n");
            return false;
        }
    }
    ci.pool = pool;
    if (!gmem_chunk[c].part && !(gmem_chunk[c].part = calloc(GMEM_PARTS, sizeof *gmem_chunk[c].part))) return false;
    for (uint32_t m = want & ~gmem_chunk[c].here; m;) {
        uint32_t at = (uint32_t)__builtin_ctz(m), n = 1;
        while (at + n < GMEM_PARTS && m >> (at + n) & 1) n++;
        if (gmem_sparse_nnew == sizeof gmem_sparse_new / sizeof gmem_sparse_new[0] && !gmem_sparse_bind()) return false;
        VmaAllocationInfo info;
        req.size = n * GMEM_SPARSE_PAGE_SIZE;
        VkResult r = vmaAllocateMemory(g_vk.vma, &req, &ci, &gmem_chunk[c].part[at], &info);
        if (r != VK_SUCCESS) {
            gmem_chunk[c].part[at] = NULL;
            LOG("[vk] the game's memory copied for the GPU: no room for more (%d)\n", r);
            return false;
        }
        gmem_sparse_new[gmem_sparse_nnew].c = c, gmem_sparse_new[gmem_sparse_nnew].at = at, gmem_sparse_new[gmem_sparse_nnew].n = n;
        gmem_sparse_new[gmem_sparse_nnew].mem = info.deviceMemory, gmem_sparse_new[gmem_sparse_nnew++].off = info.offset;
        uint32_t run = (uint32_t)((1ull << n) - 1) << at;
        gmem_chunk[c].here |= run;
        gmem_parts += n;
        m &= ~run;
    }
    return true;
}

// What shaders store there (~10 dispatches a frame in the open world: particles) is only in the copy, and the game's CPU
// writes beside it in the same pages. So of a line (64 bytes) stored to, the CPU's bytes as last copied are kept, and a
// written page brings only what the CPU changed in it. Watched on an RTX 3060 with the heap imported: the same ranges are
// stored to again every frame, and the CPU never wrote the same bytes again over a store. A line left alone like that
// and not stored to for GMEM_STORED_FRAMES (the memory may be something else's now) gets the CPU's bytes after all.
// The stores go back to the game's memory as well: its particle code reads them (main+0x66900 sorts by them, +0x51050).
// Each list copies the lines it stored to out of the GPU's copy (gmem_back_copy), and once the GPU is past it
// the changed words are put there, each only if the CPU's is still the one the list had (gmem_back_apply).
#define GMEM_STORED_FRAMES 8
#define GMEM_MIRROR_IDLE 1800
#define GMEM_STORED_MAX 8192  // (pages: 40 MB at most)
typedef struct GmemStored {
    struct GmemStored *next;
    uint64_t off, have, left, out;  // a bit per line: cpu holds it; a copy left it alone since its last store; this list's
    uint32_t frame[64];             // its last store
    uint64_t seq[64];               // the list its last bytes from the CPU went with: what an earlier one stored is old
    uint8_t cpu[4096];
} GmemStored;
static GmemStored **gmem_stored[GMEM_SPARSE_CHUNKS], *gmem_stored_all;  // by piece, then page of the piece
static uint32_t gmem_nstored;
static struct { uint64_t lo, hi; } gmem_store[2048];  // this list's stores
static uint32_t gmem_nstore;

static GmemStored *gmem_stored_page(uint64_t off, bool make) {
    GmemStored ***t = &gmem_stored[off / GMEM_SPARSE_CHUNK_SIZE];
    if (!*t && (!make || !(*t = calloc(GMEM_SPARSE_CHUNK_SIZE >> 12, sizeof **t)))) return NULL;
    GmemStored **g = &(*t)[off % GMEM_SPARSE_CHUNK_SIZE >> 12];
    if (!*g && make && gmem_nstored < GMEM_STORED_MAX && (*g = calloc(1, sizeof **g)))
        (*g)->off = off & ~0xFFFull, (*g)->next = gmem_stored_all, gmem_stored_all = *g, gmem_nstored++;
    return *g;
}

static void gmem_mirror_store(uint64_t lo, uint64_t hi) {
    if (gmem_sparse && lo >= HEAP_BASE && hi <= HEAP_BASE + gmem_size && gmem_nstore < sizeof gmem_store / sizeof gmem_store[0])
        gmem_store[gmem_nstore].lo = lo, gmem_store[gmem_nstore++].hi = hi;
}

// the copy being put together: bytes to a staging span, a region for each run of them
static struct { VkCommandBuffer cb; VkSpan sp; uint64_t at; uint32_t n; VkBufferCopy rg[256]; } gmem_out;
static void gmem_out_begin(uint64_t size) {
    if (!gmem_out.cb) {  // (behind what earlier lists read and stored there; the upload commands end with a full barrier)
        gmem_out.cb = vk_upload_cmd();
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT};
        rec_CmdPipelineBarrier2(gmem_out.cb, &(VkDependencyInfo){.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                                                 .pMemoryBarriers = &mb});
    }
    gmem_out.sp = vk_transient(size, 256);
    gmem_out.at = 0;
}
static void gmem_out_end(void) {
    if (gmem_out.n) rec_CmdCopyBuffer(gmem_out.cb, gmem_out.sp.buf, gmem_buf, gmem_out.n, gmem_out.rg);
    gmem_out.n = 0;
}
static void gmem_out_put(uint64_t off, const void *p, uint32_t size) {
    memcpy((uint8_t *)gmem_out.sp.ptr + gmem_out.at, p, size);
    VkBufferCopy *l = gmem_out.n ? &gmem_out.rg[gmem_out.n - 1] : NULL;
    if (l && l->dstOffset + l->size == off) {
        l->size += size;
    } else {
        if (gmem_out.n == sizeof gmem_out.rg / sizeof gmem_out.rg[0]) gmem_out_end();
        gmem_out.rg[gmem_out.n++] = (VkBufferCopy){gmem_out.sp.off + gmem_out.at, off, size};
    }
    gmem_out.at += size;
}

#define GMEM_BACKS 64
typedef struct { GmemStored *g; uint64_t lines; } GmemBackPage;
static struct { uint64_t seq, cap; uint32_t frame, n; VkBuffer buf; VmaAllocation mem; void *ptr; GmemBackPage *page; } gmem_back[GMEM_BACKS];
static GmemStored *gmem_stored_out[GMEM_STORED_MAX];  // the pages this list stored to
static uint32_t gmem_nstored_out;

static void gmem_back_copy(uint32_t now) {
    uint32_t n = gmem_nstored_out, i = 0, nrg = 0;
    uint64_t size = 0, at = 0;
    for (uint32_t k = 0; k < n; k++) size += (uint64_t)__builtin_popcountll(gmem_stored_out[k]->out) * 64;
    while (i < GMEM_BACKS && gmem_back[i].seq) i++;
    gmem_nstored_out = 0;
    if (i < GMEM_BACKS && gmem_back[i].cap < size) {
        if (gmem_back[i].buf) vmaDestroyBuffer(g_vk.vma, gmem_back[i].buf, gmem_back[i].mem);
        gmem_back[i].buf = VK_NULL_HANDLE, gmem_back[i].cap = 0;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size * 2, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo mi;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &gmem_back[i].buf, &gmem_back[i].mem, &mi) == VK_SUCCESS)
            gmem_back[i].cap = size * 2, gmem_back[i].ptr = mi.pMappedData;
    }
    GmemBackPage *page = i < GMEM_BACKS && gmem_back[i].cap >= size ? realloc(gmem_back[i].page, n * sizeof *page) : NULL;
    if (page) gmem_back[i].page = page;
    static VkBufferCopy rg[256];
    VkCommandBuffer cb = page && n ? vk_cmd() : VK_NULL_HANDLE;
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    if (cb) rec_CmdPipelineBarrier2(cb, &di);
    for (uint32_t k = 0; k < n; k++) {
        GmemStored *g = gmem_stored_out[k];
        if (cb) page[k] = (GmemBackPage){g, g->out};
        for (uint64_t m = cb ? g->out : 0; m; m &= m - 1, at += 64) {
            uint64_t o = g->off + __builtin_ctzll(m) * 64;
            if (nrg && rg[nrg - 1].srcOffset + rg[nrg - 1].size == o) { rg[nrg - 1].size += 64; continue; }
            if (nrg == sizeof rg / sizeof rg[0]) rec_CmdCopyBuffer(cb, gmem_buf, gmem_back[i].buf, nrg, rg), nrg = 0;
            rg[nrg++] = (VkBufferCopy){o, at, 64};
        }
        g->out = 0;
    }
    if (!cb) return;
    if (nrg) rec_CmdCopyBuffer(cb, gmem_buf, gmem_back[i].buf, nrg, rg);
    mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    rec_CmdPipelineBarrier2(cb, &di);
    barr.other = true;  // (the next store waits for this read)
    gmem_back[i].seq = vk_pending_seq(), gmem_back[i].frame = now, gmem_back[i].n = n;
}

static void gmem_back_apply(uint32_t now) {
    uint64_t done = vk_completed_seq();
    for (;;) {
        int b = -1;
        for (int i = 0; i < GMEM_BACKS; i++)
            if (gmem_back[i].seq && gmem_back[i].seq <= done && (b < 0 || gmem_back[i].seq < gmem_back[b].seq)) b = i;
        if (b < 0) return;
        const uint32_t *p = gmem_back[b].ptr;
        uint64_t seq = gmem_back[b].seq;
        gmem_back[b].seq = 0;
        if (now - gmem_back[b].frame > GMEM_STORED_FRAMES) continue;
        vmaInvalidateAllocation(g_vk.vma, gmem_back[b].mem, 0, VK_WHOLE_SIZE);
        for (uint32_t k = 0; k < gmem_back[b].n; k++) {
            GmemStored *g = gmem_back[b].page[k].g;
            for (uint64_t m = gmem_back[b].page[k].lines; m; m &= m - 1, p += 16) {
                uint32_t l = (uint32_t)__builtin_ctzll(m), *cpu = (uint32_t *)g->cpu + l * 16;
                uint32_t *mem = (uint32_t *)(uintptr_t)(HEAP_BASE + g->off + l * 64);
                if (!(g->have >> l & 1) || seq < g->seq[l]) continue;
                for (int w = 0; w < 16; w++)
                    if (p[w] != cpu[w] && __sync_bool_compare_and_swap(&mem[w], cpu[w], p[w])) cpu[w] = p[w];
            }
        }
    }
}

// A page with lines stored to. whole: the copy has nothing there yet (new, or let go since): no line is left alone.
static void gmem_stored_put(GmemStored *g, uint32_t now, bool whole) {
    uint32_t cur[1024], *old = (uint32_t *)g->cpu;
    memcpy(cur, (const void *)(uintptr_t)(HEAP_BASE + g->off), sizeof cur);
    for (uint32_t l = 0; l < 64; l++) {
        if (whole || !(g->have >> l & 1) || now - g->frame[l] > GMEM_STORED_FRAMES) {
            gmem_out_put(g->off + l * 64, &cur[l * 16], 64);
            g->left &= ~(1ull << l);
            g->seq[l] = vk_pending_seq();
        } else {
            for (uint32_t w = l * 16; w < l * 16 + 16; w++)
                if (cur[w] != old[w]) gmem_out_put(g->off + w * 4, &cur[w], 4), g->seq[l] = vk_pending_seq();
            g->left |= 1ull << l;
        }
    }
    memcpy(g->cpu, cur, sizeof cur);
}

static void gmem_stored_note(uint32_t now) {  // after the copy: this list's stores
    for (uint32_t i = 0; i < gmem_nstore; i++) {
        uint64_t lo = (gmem_store[i].lo - HEAP_BASE) & ~63ull, hi = gmem_store[i].hi - HEAP_BASE;
        for (uint64_t pg = lo & ~0xFFFull; pg < hi; pg += 4096) {
            GmemStored *g = gmem_stored_page(pg, true);
            if (!g) continue;
            // (a part that couldn't be had reads zeros: they stay out of the game's memory)
            bool held = gmem_chunk[pg / GMEM_SPARSE_CHUNK_SIZE].held >> (pg % GMEM_SPARSE_CHUNK_SIZE >> 16) & 1;
            if (held && !g->out) gmem_stored_out[gmem_nstored_out++] = g;
            uint64_t made = 0;
            for (uint64_t o = pg > lo ? pg : lo; o < hi && o < pg + 4096; o += 64) {
                uint32_t l = (uint32_t)(o - pg) >> 6;
                if (!(g->have >> l & 1)) memcpy(g->cpu + (o - pg), (const void *)(uintptr_t)(HEAP_BASE + o), 64), made |= 1ull << l, g->seq[l] = vk_pending_seq();
                g->frame[l] = now;
                if (held) g->out |= 1ull << l;
                g->left &= ~(1ull << l);
            }
            // (written since the copy looked: those bytes aren't the copy's, the next one brings the page whole)
            if (made && !plat_any_written(HEAP_BASE + pg, 4096)) g->have |= made;
        }
    }
    gmem_nstore = 0;
    if (gmem_nstored_out) gmem_back_copy(now);
}

static void gmem_stored_expire(uint32_t now) {
    static uint32_t last;
    if (now == last) return;
    last = now;
    for (GmemStored *g = gmem_stored_all; g; g = g->next) {
        uint64_t old = 0;
        for (uint64_t m = g->left; m; m &= m - 1)
            if (now - g->frame[__builtin_ctzll(m)] > GMEM_STORED_FRAMES) old |= m & -m;
        if (!old) continue;
        gmem_out_begin((uint64_t)__builtin_popcountll(old) * 64);
        for (uint64_t m = old; m; m &= m - 1) gmem_out_put(g->off + __builtin_ctzll(m) * 64, g->cpu + __builtin_ctzll(m) * 64, 64);
        gmem_out_end();
        g->left &= ~old;
    }
}

void vk_gmem_mirror_copy(void) {
    if (!g_vk.heap_mirror || !gmem_sparse) return;
    static uint64_t pages[513];
    uint32_t now = (uint32_t)renderer_present_count();
    // (a copy costs memory, and little to make again: what nobody read for a minute or less goes. Ten minutes around the
    // map had left 375 MB, of which 40 to 50 were read in any ten seconds)
    static uint32_t looked;
    if (now - looked > 300) looked = now, (void)gmem_sparse_drop(UINT64_MAX, GMEM_MIRROR_IDLE);
    gmem_out.cb = VK_NULL_HANDLE;
    gmem_back_apply(now);
    gmem_stored_expire(now);
    for (uint32_t i = 0; i < gmem_mirror_n; i++) {
        uint32_t c = gmem_mirror_list[i], fresh = gmem_chunk[c].need & ~gmem_chunk[c].held, empty = fresh;
        uint64_t off = c * GMEM_SPARSE_CHUNK_SIZE, base = HEAP_BASE + off, size = gmem_size - off, copy[8] = {0};
        if (size > GMEM_SPARSE_CHUNK_SIZE) size = GMEM_SPARSE_CHUNK_SIZE;
        // (the flags first, then the bytes: what is written in between is in the next list's pages)
        if (gmem_chunk[c].held && plat_any_written(base, size)) {
            long n = plat_written_pages(base, size, pages, 513);
            if (n < 0) vk_tex_range_written(base, size), fresh |= gmem_chunk[c].held;  // (as hc_list_begin)
            else vk_tex_pages_written(pages, n);
            for (long k = 0; k < n; k++) {
                uint32_t p = (uint32_t)((pages[k] - base) >> 12);
                if (gmem_chunk[c].held >> (p >> 4) & 1) copy[p >> 6] |= 1ull << (p & 63);
            }
        }
        gmem_chunk[c].held |= gmem_chunk[c].need;
        gmem_chunk[c].need = 0;
        for (uint32_t m = fresh; m; m &= m - 1) copy[__builtin_ctz(m) >> 2] |= 0xFFFFull << ((__builtin_ctz(m) & 3) * 16);
        uint32_t total = 0;
        for (int w = 0; w < 8; w++) total += (uint32_t)__builtin_popcountll(copy[w]);
        if (!total) continue;
        gmem_out_begin((uint64_t)total << 12);
        for (uint32_t w = 0; w < 8; w++)
            for (uint64_t m = copy[w]; m; m &= m - 1) {
                uint64_t o = off + ((uint64_t)(w * 64 + __builtin_ctzll(m)) << 12);
                GmemStored *g = gmem_stored_page(o, false);
                if (g) gmem_stored_put(g, now, empty >> (w * 4 + __builtin_ctzll(m) / 16) & 1);
                else gmem_out_put(o, (const void *)(uintptr_t)(HEAP_BASE + o), 4096);
            }
        gmem_out_end();
    }
    gmem_mirror_n = 0;
    gmem_stored_note(now);
}

// Piece c for the GPU (with the mirror the 64 KB parts in `want`): imported now, bound with the next submission
// (gmem_sparse_bind). Out of memory, the pieces nobody used lately go, and nothing else is imported for half a second;
// vertices and constants are copied meanwhile.
static bool gmem_sparse_import(uint64_t c, uint32_t want) {
    uint64_t now = renderer_present_count(), offset = c * GMEM_SPARSE_CHUNK_SIZE, bytes = gmem_size - offset;
    if (now < gmem_sparse_retry) return false;
    if (bytes > GMEM_SPARSE_CHUNK_SIZE) bytes = GMEM_SPARSE_CHUNK_SIZE;
    uint64_t t0 = profd ? SDL_GetTicksNS() : 0;
    bool fresh = !gmem_chunk[c].mem && !gmem_chunk[c].here;
    bool ok = g_vk.heap_mirror ? gmem_mirror_alloc((uint32_t)c, want)
              : gmem_sparse_nnew < sizeof gmem_sparse_new / sizeof gmem_sparse_new[0] && gmem_sparse_import_range(offset, bytes, &gmem_chunk[c].mem);
    if (fresh && (gmem_chunk[c].mem || gmem_chunk[c].here)) gmem_sparse_nmem++;
    if (!ok) {
        gmem_sparse_retry = now + 30;
        (void)vk_gmem_sparse_trim(UINT64_MAX);
        return false;
    }
    if (profd) prof_heap_range_checks++, prof_heap_range_check_ns += SDL_GetTicksNS() - t0;
    if (!g_vk.heap_mirror) {
        gmem_sparse_new[gmem_sparse_nnew].c = (uint32_t)c, gmem_sparse_new[gmem_sparse_nnew].at = 0, gmem_sparse_new[gmem_sparse_nnew].n = GMEM_PARTS;
        gmem_sparse_new[gmem_sparse_nnew].mem = gmem_chunk[c].mem, gmem_sparse_new[gmem_sparse_nnew++].off = 0;
    }
    static uint64_t logged;
    uint64_t mb = gmem_sparse_mb();
    if (mb >= logged + 64 || !logged) {  // (#1405: it shares the heap with VMA)
        logged = mb ? mb : 1;
        LOG("[vk] sparse guest heap: %llu MB of the game's heap %s, of %u pieces (frame %llu)\n", (unsigned long long)mb,
            g_vk.heap_mirror ? "copied for the GPU" : "imported", gmem_sparse_nmem, (unsigned long long)now);
    }
    return true;
}

// The GPU will use [addr, end) of the heap in this list, in place. False: not all of it can be.
static bool gmem_sparse_want(uint64_t addr, uint64_t end) {
    if (addr < HEAP_BASE) addr = HEAP_BASE;
    if (end > HEAP_BASE + gmem_size) end = HEAP_BASE + gmem_size;
    if (end <= addr) return end == addr;
    uint64_t now = renderer_present_count();
    for (uint64_t c = (addr - HEAP_BASE) / GMEM_SPARSE_CHUNK_SIZE; c <= (end - 1 - HEAP_BASE) / GMEM_SPARSE_CHUNK_SIZE; c++) {
        gmem_chunk[c].used = now;
        if (gmem_chunk[c].drop) gmem_chunk[c].drop = false, gmem_sparse_ndrop--;  // (it stays)
        if (!g_vk.heap_mirror) {
            if (!gmem_chunk[c].mem && !gmem_sparse_import(c, 0)) return false;
            continue;
        }
        uint64_t base = HEAP_BASE + c * GMEM_SPARSE_CHUNK_SIZE, lo = addr > base ? addr - base : 0, hi = end - base;
        if (hi > GMEM_SPARSE_CHUNK_SIZE) hi = GMEM_SPARSE_CHUNK_SIZE;
        uint32_t want = (uint32_t)((2ull << ((hi - 1) >> 16)) - (1ull << (lo >> 16)));
        if (want & ~gmem_chunk[c].here && !gmem_sparse_import(c, want)) return false;
        if (!gmem_chunk[c].need) gmem_mirror_list[gmem_mirror_n++] = (uint32_t)c;
        gmem_chunk[c].need |= want;
    }
    if (profd) prof_heap_range_cached++;
    return true;
}

// Before a submission: the pieces its list asked for bound, and the ones to let go unbound.
static bool gmem_sparse_bind(void) {
    static VkSparseMemoryBind binds[sizeof gmem_sparse_new / sizeof gmem_sparse_new[0] + GMEM_SPARSE_CHUNKS];
    uint32_t n = 0, ndead = gmem_sparse_ndead;
    uint64_t now = renderer_present_count(), signal_value = gmem_sparse_bind_seq + 1;
    for (uint32_t i = 0; i < gmem_sparse_nnew; i++)
        binds[n++] = (VkSparseMemoryBind){
            .resourceOffset = gmem_sparse_new[i].c * GMEM_SPARSE_CHUNK_SIZE + gmem_sparse_new[i].at * GMEM_SPARSE_PAGE_SIZE,
            .size = gmem_sparse_new[i].n * GMEM_SPARSE_PAGE_SIZE, .memory = gmem_sparse_new[i].mem, .memoryOffset = gmem_sparse_new[i].off};
    for (uint64_t c = 0; c < GMEM_SPARSE_CHUNKS && gmem_sparse_ndrop; c++) {
        if (!gmem_chunk[c].drop) continue;
        gmem_chunk[c].drop = false;
        gmem_sparse_ndrop--;
        if (gmem_sparse_ndead == GMEM_SPARSE_CHUNKS) continue;
        binds[n++] = (VkSparseMemoryBind){.resourceOffset = c * GMEM_SPARSE_CHUNK_SIZE, .size = GMEM_SPARSE_CHUNK_SIZE};
        gmem_sparse_dead[gmem_sparse_ndead].mem = gmem_chunk[c].mem;
        gmem_sparse_dead[gmem_sparse_ndead].part = gmem_chunk[c].part;
        gmem_sparse_dead[gmem_sparse_ndead].here = gmem_chunk[c].here;
        gmem_sparse_dead[gmem_sparse_ndead++].seq = signal_value;
        gmem_parts -= (uint32_t)__builtin_popcount(gmem_chunk[c].here);
        gmem_chunk[c].mem = VK_NULL_HANDLE;
        gmem_chunk[c].part = NULL;
        gmem_chunk[c].here = gmem_chunk[c].held = 0;
        gmem_sparse_nmem--;
    }
    if (!n) return true;
    for (uint32_t i = 0; i < n; i++)  // (the heap's last piece)
        if (binds[i].size > gmem_size - binds[i].resourceOffset) binds[i].size = gmem_size - binds[i].resourceOffset;
    // Sparse binds and queue submissions share g_vk.queue, which Vulkan requires to be externally synchronized.
    // Drain prior recorder packets before binding; later submissions wait on this bind's timeline value.
    rec_drain();
    VkSparseBufferMemoryBindInfo buffer_bind = {.buffer = gmem_buf, .bindCount = n, .pBinds = binds};
    uint64_t wait_value = submit_seq;
    VkTimelineSemaphoreSubmitInfo timeline = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = wait_value ? 1u : 0u,
        .pWaitSemaphoreValues = wait_value ? &wait_value : NULL,
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &signal_value};
    VkBindSparseInfo bind_info = {
        .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
        .pNext = &timeline,
        .waitSemaphoreCount = wait_value ? 1u : 0u,
        .pWaitSemaphores = wait_value ? &g_vk.timeline : NULL,
        .bufferBindCount = 1,
        .pBufferBinds = &buffer_bind,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &gmem_sparse_timeline};
    pthread_mutex_lock(&g_vk_queue_lock);
    VkResult r = vkQueueBindSparse(g_vk.queue, 1, &bind_info, VK_NULL_HANDLE);
    pthread_mutex_unlock(&g_vk_queue_lock);
    if (r != VK_SUCCESS) {
        // (a list that can't see the new pieces reads zeros there; they are asked for again by the next one)
        LOG("[vk] sparse guest heap batch binding failed (%d): %u pieces\n", r, n);
        for (int i = 0; i < GMEM_BACKS; i++)
            if (gmem_back[i].seq == vk_pending_seq()) gmem_back[i].n = 0;
        for (uint32_t i = 0; i < gmem_sparse_nnew; i++) {
            uint32_t c = gmem_sparse_new[i].c, at = gmem_sparse_new[i].at;
            if (g_vk.heap_mirror) {
                vmaFreeMemory(g_vk.vma, gmem_chunk[c].part[at]);
                gmem_chunk[c].part[at] = NULL;
                uint32_t run = (uint32_t)((1ull << gmem_sparse_new[i].n) - 1) << at;
                gmem_chunk[c].here &= ~run, gmem_chunk[c].held &= ~run;
                gmem_parts -= gmem_sparse_new[i].n;
                if (gmem_chunk[c].here) continue;
            } else {
                gmem_piece_free(gmem_chunk[c].mem, NULL);
                gmem_chunk[c].mem = VK_NULL_HANDLE;
            }
            gmem_sparse_nmem--;
        }
        for (uint32_t i = gmem_sparse_nnew, d = ndead; i < n; i++, d++) {  // (still bound)
            uint64_t c = binds[i].resourceOffset / GMEM_SPARSE_CHUNK_SIZE;
            gmem_chunk[c].mem = gmem_sparse_dead[d].mem, gmem_chunk[c].part = gmem_sparse_dead[d].part;
            gmem_chunk[c].here = gmem_sparse_dead[d].here;
            gmem_parts += (uint32_t)__builtin_popcount(gmem_chunk[c].here);
            gmem_sparse_nmem++;
        }
        gmem_sparse_ndead = ndead;
        gmem_sparse_nnew = 0;
        gmem_sparse_retry = now + 30;
        return false;
    }
    gmem_sparse_bind_seq = signal_value;
    gmem_sparse_nnew = 0;
    return true;
}

void vk_gmem_sparse_submit(void) {
    if (gmem_sparse && (gmem_sparse_nnew || gmem_sparse_ndrop)) (void)gmem_sparse_bind();
}

void vk_gmem_sparse_collect(void) {
    if (!gmem_sparse_ndead) return;
    uint64_t done = 0;
    if (vkGetSemaphoreCounterValue(g_vk.dev, gmem_sparse_timeline, &done) != VK_SUCCESS) return;
    uint32_t k = 0;
    for (uint32_t i = 0; i < gmem_sparse_ndead; i++) {
        if (gmem_sparse_dead[i].seq > done) gmem_sparse_dead[k++] = gmem_sparse_dead[i];
        else gmem_piece_free(gmem_sparse_dead[i].mem, gmem_sparse_dead[i].part);
    }
    gmem_sparse_ndead = k;
}

// Up to `bytes` of the pieces unused for `idle` frames go with the next submission, the longest unused first. How many
// bytes. (Not with the heap copy, a discrete GPU's: it copies from them.)
static int hc_nch;
static uint64_t gmem_sparse_drop(uint64_t bytes, uint64_t idle) {
    if (!gmem_sparse || hc_nch) return 0;
    uint64_t now = renderer_present_count(), got = 0;
    while (got < bytes) {
        int old = -1;
        for (uint64_t c = 0; c < GMEM_SPARSE_CHUNKS; c++)
            if ((gmem_chunk[c].mem || gmem_chunk[c].here) && !gmem_chunk[c].drop && now - gmem_chunk[c].used > idle &&
                (old < 0 || gmem_chunk[c].used < gmem_chunk[old].used) &&
                // (what a shader stored is only there)
                !(g_vk.heap_mirror && vk_gpu_stores_to(HEAP_BASE + c * GMEM_SPARSE_CHUNK_SIZE, HEAP_BASE + (c + 1) * GMEM_SPARSE_CHUNK_SIZE)))
                old = (int)c;
        if (old < 0) break;
        gmem_chunk[old].drop = true;
        gmem_sparse_ndrop++;
        got += g_vk.heap_mirror ? __builtin_popcount(gmem_chunk[old].here) * GMEM_SPARSE_PAGE_SIZE : GMEM_SPARSE_CHUNK_SIZE;
    }
    static uint64_t last_log;
    if (got && idle == GMEM_SPARSE_IDLE && (now - last_log > 600 || !last_log)) {
        last_log = now;
        LOG("[vk] sparse guest heap: %llu MB of %u MB let go, unused for %d+ frames (frame %llu)\n", (unsigned long long)(got >> 20),
            (unsigned)gmem_sparse_mb(), (int)idle, (unsigned long long)now);
    }
    return got;
}
uint64_t vk_gmem_sparse_trim(uint64_t bytes) {  // room wanted in video memory
    return gmem_sparse_drop(bytes, GMEM_SPARSE_IDLE);
}
#endif

static uint64_t gmem_tried;  // heap size the import was last attempted for (gmem_info imports / re-imports)
bool gmem_mapped;     // the heap is GPU memory mapped at its addresses (backend_heap_set): no import
// No guest heap for shaders (no host memory import, or it failed, #1375): their global memory reads return zero and
// their stores go nowhere, so nothing in guest memory waits for the GPU's stores (gw_note)
static bool gmem_none;
static bool gmem_auto_failed;  // (Windows) Automatic picked "Use less RAM" and the GPU couldn't (backend_heap_sparse)

#ifdef __linux__
#include <errno.h>
#include <fcntl.h>
#if defined(__has_include) && __has_include(<linux/dma-heap.h>)
#include <linux/dma-heap.h>
#else  // (kernel headers older than 5.6: the uapi definitions, unchanged since)
#include <linux/types.h>
struct dma_heap_allocation_data {
    __u64 len;
    __u32 fd;
    __u32 fd_flags;
    __u64 heap_flags;
};
#define DMA_HEAP_IOC_MAGIC 'H'
#define DMA_HEAP_IOCTL_ALLOC _IOWR(DMA_HEAP_IOC_MAGIC, 0x0, struct dma_heap_allocation_data)
#endif
#include <sys/ioctl.h>
#include <sys/mman.h>
// On amdgpu the import is a userptr buffer, and the kernel gets every page of every userptr buffer again at each
// submission: on the Steam Deck ~4 ms a submit for the 3 GB heap (0.03 ms without it), half of a 40 ms frame. So
// there the heap is GPU memory from the start: the first SetHeapSize (kernel.c), before the game has touched the
// heap, backs the heap's addresses with a dma-buf the GPU also has as a buffer; the shaders' global memory and the
// vertex reads use it in place, as they did the import. ARM's Mali blob (RK3588) faults on the import instead
// (TRANSLATION_FAULT reading it within seconds), so the backing is chosen with SAVAGEWIND_VK_HEAP:
//   import   the host-pointer import (gmem_import), no backing here (also SAVAGEWIND_VK_HEAP_IMPORT=1)
//   export   Vulkan memory exported as a dma-buf and mapped over the heap (the default on RADV)
//   dmaheap  a dma-buf from the kernel's dma-buf heap (SAVAGEWIND_VK_DMA_HEAP: its name, default "system"), mapped over
//            the heap and imported into Vulkan, as the Mali wrapper ICDs' WSI shares its images
// Unset: export on RADV and Turnip (which has no host-pointer import: without a backing the shaders' global memory read
// zeros), import elsewhere.
enum { HEAP_IMPORT, HEAP_EXPORT, HEAP_DMAHEAP };

static int heap_mode(void) {
    const char *e = getenv("SAVAGEWIND_VK_HEAP");
    if (e && !strcmp(e, "export")) return HEAP_EXPORT;
    if (e && !strcmp(e, "dmaheap")) return HEAP_DMAHEAP;
    if (e && !strcmp(e, "import")) return HEAP_IMPORT;
    if (e && *e) LOG("[vk] SAVAGEWIND_VK_HEAP=%s: not import / export / dmaheap, the default instead\n", e);
    if (getenv("SAVAGEWIND_VK_HEAP_IMPORT")) return HEAP_IMPORT;
    return g_vk.radv || g_vk.turnip ? HEAP_EXPORT : HEAP_IMPORT;
}

static void heap_unmap(uint64_t size) {  // the heap's addresses back to plain memory (nothing has used them yet)
    mmap((void *)(uintptr_t)HEAP_BASE, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
}

static VkBuffer heap_buffer(uint64_t size) {
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | (maxwell_gmem_bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0)};
    VkBuffer buf = VK_NULL_HANDLE;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) return VK_NULL_HANDLE;
    return buf;
}

static void heap_done(VkBuffer buf, VkDeviceMemory mem, uint64_t size, const char *how) {
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    gmem_mapped = true;
    LOG("[vk] guest heap is GPU memory (%s): %llu MB\n", how, (unsigned long long)(size >> 20));
}

// export: Vulkan memory of the heap's size, exported as a dma-buf, mapped over the heap. Host-cached first (the game's
// own memory), not device-local where there is a choice (RADV: VRAM); a unified-memory GPU (Mali) has only
// device-local types, so there they are allowed.
static void heap_export(uint64_t size) {
    uint32_t type = UINT32_MAX;
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (int pass = 0; pass < 4 && type == UINT32_MAX; pass++)  // (cached / any) x (not device-local / unified memory)
        for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++) {
            VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
            bool local_ok = pass >= 2 && !g_vk.radv;
            if ((f & want) == want && (local_ok || !(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) &&
                ((pass & 1) || (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) && !(f & VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD))
                type = i;
        }
    PFN_vkGetMemoryFdKHR get_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryFdKHR");
    if (type == UINT32_MAX || !get_fd) { LOG("[vk] guest heap export: no memory type for it, imported instead\n"); return; }
    VkExportMemoryAllocateInfo ex = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                     .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkMemoryAllocateFlagsInfo af;
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = gmem_alloc_chain(&af, &ex), .allocationSize = size,
                               .memoryTypeIndex = type};
    VkDeviceMemory mem;
    VkResult r = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) {
        // (amdgpu holds an import to the same limit, and reads the whole heap in before it refuses: 15 s and 1 GB, #589)
        if (g_vk.radv) g_vk.host_import = false;
        LOG("[vk] guest heap export: allocation failed (%d), %s\n", r, g_vk.radv ? "the shaders go without it" : "imported instead");
        return;
    }
    VkMemoryGetFdInfoKHR gi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = mem,
                               .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    int fd = -1;
    if (get_fd(g_vk.dev, &gi, &fd) != VK_SUCCESS || fd < 0) {
        LOG("[vk] guest heap export: no dma-buf, imported instead\n");
        vkFreeMemory(g_vk.dev, mem, NULL);
        return;
    }
    void *p = mmap((void *)(uintptr_t)HEAP_BASE, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    close(fd);  // (the mapping keeps the dma-buf)
    if (p != (void *)(uintptr_t)HEAP_BASE) {
        LOG("[vk] guest heap export: mapping the dma-buf failed (%s), imported instead\n", strerror(errno));
        heap_unmap(size);
        vkFreeMemory(g_vk.dev, mem, NULL);
        return;
    }
    VkBuffer buf = heap_buffer(size);
    if (!buf || vkBindBufferMemory(g_vk.dev, buf, mem, 0) != VK_SUCCESS) {
        LOG("[vk] guest heap export: no buffer for it, imported instead\n");
        if (buf) vkDestroyBuffer(g_vk.dev, buf, NULL);
        heap_unmap(size);
        vkFreeMemory(g_vk.dev, mem, NULL);
        return;
    }
    char how[64];
    snprintf(how, sizeof how, "exported dma-buf mapped at the heap, type %u", type);
    extern uint64_t g_mem_direct_lo, g_mem_direct_hi;  // (control_mem.h: the control peeks copy in place here)
    g_mem_direct_lo = HEAP_BASE, g_mem_direct_hi = HEAP_BASE + size;
    heap_done(buf, mem, size, how);
}

// dmaheap: a dma-buf from /dev/dma_heap/<name>, mapped over the heap, imported into Vulkan (it then owns the fd).
static void heap_dmaheap(uint64_t size) {
    const char *name = getenv("SAVAGEWIND_VK_DMA_HEAP");
    if (!name || !*name) name = "system";
    char path[128];
    snprintf(path, sizeof path, "/dev/dma_heap/%s", name);
    int hfd = open(path, O_RDONLY | O_CLOEXEC);
    if (hfd < 0) { LOG("[vk] guest heap dmaheap: can't open %s (%s), imported instead\n", path, strerror(errno)); return; }
    struct dma_heap_allocation_data d = {.len = size, .fd_flags = O_RDWR | O_CLOEXEC};
    int r = ioctl(hfd, DMA_HEAP_IOCTL_ALLOC, &d);
    int err = errno;
    close(hfd);
    if (r < 0) { LOG("[vk] guest heap dmaheap: %llu MB from %s failed (%s), imported instead\n", (unsigned long long)(size >> 20), path, strerror(err)); return; }
    int fd = (int)d.fd;
    PFN_vkGetMemoryFdPropertiesKHR fdp = (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryFdPropertiesKHR");
    VkMemoryFdPropertiesKHR mfp = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    VkResult vr = fdp ? fdp(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &mfp) : VK_ERROR_EXTENSION_NOT_PRESENT;
    VkBuffer buf = heap_buffer(size);
    VkMemoryRequirements req = {0};
    if (buf) vkGetBufferMemoryRequirements(g_vk.dev, buf, &req);
    uint32_t bits = mfp.memoryTypeBits & req.memoryTypeBits;
    if (vr != VK_SUCCESS || !buf || !bits) {
        LOG("[vk] guest heap dmaheap: the driver won't take the dma-buf (%d, types %#x & %#x), imported instead\n", vr,
            mfp.memoryTypeBits, req.memoryTypeBits);
        if (buf) vkDestroyBuffer(g_vk.dev, buf, NULL);
        close(fd);
        return;
    }
    void *p = mmap((void *)(uintptr_t)HEAP_BASE, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    if (p != (void *)(uintptr_t)HEAP_BASE) {
        LOG("[vk] guest heap dmaheap: mapping the dma-buf failed (%s), imported instead\n", strerror(errno));
        heap_unmap(size);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        close(fd);
        return;
    }
    uint32_t type = (uint32_t)__builtin_ctz(bits);
    VkDeviceMemory mem = VK_NULL_HANDLE;
    vr = VK_ERROR_UNKNOWN;
    for (int dedicated = 0; dedicated < 2 && vr != VK_SUCCESS; dedicated++) {  // (some drivers want imports dedicated)
        int ifd = dup(fd);  // (a successful import owns its fd; a failed one leaves it with us)
        if (ifd < 0) break;
        VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .buffer = buf};
        VkImportMemoryFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .pNext = dedicated ? &ded : NULL,
                                       .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = ifd};
        VkMemoryAllocateFlagsInfo af;
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = gmem_alloc_chain(&af, &imp),
                                   .allocationSize = req.size > size ? req.size : size, .memoryTypeIndex = type};
        vr = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
        if (vr != VK_SUCCESS) close(ifd);
    }
    close(fd);  // (the mapping and the import keep the dma-buf)
    if (vr != VK_SUCCESS || vkBindBufferMemory(g_vk.dev, buf, mem, 0) != VK_SUCCESS) {
        LOG("[vk] guest heap dmaheap: importing the dma-buf failed (%d), imported instead\n", vr);
        if (mem) vkFreeMemory(g_vk.dev, mem, NULL);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        heap_unmap(size);
        return;
    }
    char how[96];
    snprintf(how, sizeof how, "dma-buf from %s mapped at the heap, imported as type %u", path, type);
    extern uint64_t g_mem_direct_lo, g_mem_direct_hi;  // (control_mem.h: the control peeks copy in place here)
    g_mem_direct_lo = HEAP_BASE, g_mem_direct_hi = HEAP_BASE + size;
    heap_done(buf, mem, size, how);
}

void backend_heap_set(uint64_t size) {
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_VK_NO_GMEM") != NULL;
    if (gmem_mapped && size > gmem_size)
        LOG("[vk] guest heap grew to %llu MB past the %llu MB mapped: the rest is copied, not shared\n",
            (unsigned long long)(size >> 20), (unsigned long long)(gmem_size >> 20));
    if (off || gmem_mapped || gmem_buf || !size) return;
    vk_wait_ready();
    int mode = heap_mode();
    if (mode == HEAP_IMPORT) return;
    if (!g_vk.dmabuf) { LOG("[vk] guest heap: the driver has no dma-buf support, imported instead\n"); return; }
    size = (size + 0x1FFFFF) & ~0x1FFFFFull;  // (2 MB pages)
    if (mode == HEAP_EXPORT) heap_export(size);
    else heap_dmaheap(size);
}
#else
void backend_heap_set(uint64_t size) { (void)size; }
#endif

static uint64_t gmem_want(void) {
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    return want > HEAP_MAX ? HEAP_MAX : want;
}

#ifdef _WIN32
// The heap in parts (the sparse heap, the copies of heap_mirror) is made as the game asks for its heap, before that has
// any memory: if the GPU can't, the heap is still committed and imported whole, as on any other PC. (Until 0.8.0 the
// first draw made it, too late for that: an error box and a restart, for Automatic too.)
void backend_heap_sparse(void) {
    vk_wait_ready();
    uint64_t want = gmem_want();
    if (getenv("SAVAGEWIND_VK_NO_GMEM") || !g_vk.host_import || gmem_buf || !want) return;
    gpu_lock();  // (it binds the first piece, and the boot picture is drawn from a thread of its own meanwhile)
    if (g_vk.heap_mirror && !gmem_sparse_create(want)) g_vk.heap_mirror = false;  // (imported: in parts, or whole)
    bool ok = gmem_buf || !plat_guest_sparse_heap_enabled() || gmem_sparse_create(want);
    gpu_unlock();
    if (ok) return;
    if (!getenv("SAVAGEWIND_VK_SPARSE_HEAP")) {
        if (g_settings.sparse_heap != SPARSE_HEAP_ON) {  // (Automatic: nobody asked for it, so nobody is told)
            LOG("[vk] sparse guest heap: can't be used here, though Automatic picked it: the whole heap this time\n");
            plat_guest_sparse_heap_off();
            gmem_auto_failed = true;
            return;
        }
        // On: the player asked for it, and gets the game back
        char reason[512];
        size_t n = 0;
        n += (size_t)snprintf(reason + n, sizeof reason - n, "This graphics card or its driver can't do \"Use less RAM\" (sparse_heap):");
        if (!g_vk.sparse_buffer && n < sizeof reason)
            n += (size_t)snprintf(reason + n, sizeof reason - n, "\n- sparse buffer or residency support is unavailable");
        if (!g_vk.sparse_queue && n < sizeof reason)
            n += (size_t)snprintf(reason + n, sizeof reason - n, "\n- no selected queue supports sparse binding");
        if (!g_vk.sparse_nonresident_strict && n < sizeof reason)
            n += (size_t)snprintf(reason + n, sizeof reason - n, "\n- strict nonresident access is unavailable");
        if (!g_vk.sparse_host_import && n < sizeof reason)
            n += (size_t)snprintf(reason + n, sizeof reason - n, "\n- the sparse host-memory import probe failed");
        if (n < sizeof reason)
            snprintf(reason + n, sizeof reason - n,
                     "\n- sparse heap initialization or host-memory binding failed (see the log for details)");
        LOG("[vk] sparse guest heap initialization failed; disabling it, saving sparse_heap=off and restarting after the error dialog closes\n");
        g_settings.sparse_heap = SPARSE_HEAP_OFF;
        settings_save();
        char message[1024];
        snprintf(message, sizeof message, "%s\n\nAdapter: %s\nThe option has been turned off. The game will restart when you close this message.",
                 reason, g_vk.props.deviceName);
        if (!SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Use less RAM isn't available", message, NULL))
            LOG("[vk] could not show sparse heap error dialog: %s\n", SDL_GetError());
        if (setenv("SAVAGEWIND_VK_SPARSE_HEAP", "0", 1) != 0)
            FATAL("could not disable the sparse heap for the automatic restart\n");
        plat_exec(NULL);
        FATAL("could not restart with the sparse heap disabled\n");
    }
    LOG("[vk] sparse guest heap initialization failed with SAVAGEWIND_VK_SPARSE_HEAP=1; leaving the setting unchanged\n");
    FATAL("sparse guest heap initialization failed (the lines above say why): this GPU or driver can't use "
          "it. Start without SAVAGEWIND_VK_SPARSE_HEAP=1\n");
}

// The whole heap is imported as the game makes it (its one SetHeapSize a boot, kernel.c), before it has the address: an
// import on Windows loses what is written to the first byte of a page at that moment (1094 of 2000 in a test program, RTX 3060), and
// the first draw, where it was until now, comes with the game's threads at work. If it can't be, gmem_info tries then.
void backend_heap_committed(void) {
    if (getenv("SAVAGEWIND_VK_NO_GMEM") || plat_guest_sparse_heap_enabled() || g_vk.heap_mirror) return;
    vk_wait_ready();
    if (g_vk.host_import && !gmem_buf) (void)gmem_import(gmem_want());
}
#endif

// Intel's Xe-architecture GPUs (Arc, and the integrated ones Mesa names by codename: Meteor Lake, Arrow Lake, Lunar
// Lake, Alchemist, Battlemage). Only on them, for now, does a missing guest heap take the path without it (gmem_none,
// #1375: an Arc 140T on Mesa's xe driver, whose heap import failed), and on RADV (#589: a Ryzen 3 3200G with 8 GB, where
// the heap is past what amdgpu shares, half of the RAM); SAVAGEWIND_VK_NO_GMEM=1 takes it anywhere (tests).
static bool gpu_intel_arc(void) {
    if (getenv("SAVAGEWIND_VK_NO_GMEM")) return true;
    const char *n = g_vk.props.deviceName;
    return g_vk.props.vendorID == 0x8086 && (strstr(n, "Arc") || strstr(n, "(MTL") || strstr(n, "(ARL") ||
                                             strstr(n, "(LNL") || strstr(n, "(DG2") || strstr(n, "(BMG"));
}

// Without the shared memory: the GPUs above, and one that could neither do the "Use less RAM" Automatic picked nor import
// the whole heap (an Intel graphics card with little shared memory). With zeros in its place every draw waited for the
// GPU: 2 to 4 fps (#589).
static bool gmem_goes_without(void) { return g_vk.radv || gpu_intel_arc() || gmem_auto_failed; }

VkDescriptorBufferInfo gmem_info(void) {
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_VK_NO_GMEM") != NULL || !g_vk.host_import;
    uint64_t want = gmem_want();
    if (!off && !gmem_mapped) {
#ifdef _WIN32
        if (gmem_sparse) {  // (made by backend_heap_sparse)
            if (want > gmem_size) gmem_size = want;
        } else
#endif
        if (want > gmem_size && !gmem_import(want)) {
            LOG("[vk] guest heap import failed (%llu MB): shader global memory reads return zero\n", (unsigned long long)(want >> 20));
            off = 1;
            if (!gmem_buf) gmem_none = gmem_goes_without();
            if (!gmem_buf && gmem_auto_failed)
                LOG("[vk] shared memory: neither \"Use less RAM\" nor the whole heap works on this GPU: the game's data is copied to it instead\n");
        }
    } else if (off && !gmem_mapped && !gmem_buf) {
        gmem_none = gmem_goes_without();
    }
    if (maxwell_gmem_bda) {  // (GMemInfo: the heap's device address and the size mapped there; zeros without one)
        static VkBuffer addr_of;
        static VkDeviceAddress addr;
        if (gmem_buf && addr_of != gmem_buf) {
            VkBufferDeviceAddressInfo ai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = gmem_buf};
            addr = vkGetBufferDeviceAddress(g_vk.dev, &ai);
            addr_of = gmem_buf;
        }
        const uint64_t info[2] = {gmem_buf ? addr : 0, gmem_buf ? gmem_size : 0};
        return ubo_span(copy_dedupe(DEDUPE_GMEM, info, sizeof info, 256), sizeof info);
    }
    if (gmem_buf) {
        // The heap's first maxwell_gmem_split_at bytes (GMEM_BUFFER_INDEX); the rest is the second binding (gmem_info_hi): one binding
        // of all of it is past some drivers' maxStorageBufferRange (Mali-G610: 2 GB, the heap 3 GB)
        // (maxwell_gmem_split off: one binding of the whole heap, as before)
        uint64_t range = maxwell_gmem_split && gmem_size > maxwell_gmem_split_at ? maxwell_gmem_split_at : gmem_size, lim = g_vk.props.limits.maxStorageBufferRange;
        if (maxwell_gmem_split && range > lim) range = lim & ~0xFFFFull;
        return (VkDescriptorBufferInfo){gmem_buf, 0, range};
    }
    static uint32_t zero[1024];
    VkSpan s = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){s.buf, s.off, sizeof zero};
}

// The heap past maxwell_gmem_split_at (GMEM2_BUFFER_INDEX), or a small zeroed buffer when it is no larger than that
VkDescriptorBufferInfo gmem_info_hi(void) {
    VkDescriptorBufferInfo lo = gmem_info();  // (makes the import first where there is one)
    if (gmem_buf && lo.buffer == gmem_buf && gmem_size > maxwell_gmem_split_at) {
        uint64_t range = gmem_size - maxwell_gmem_split_at, lim = g_vk.props.limits.maxStorageBufferRange;
        if (range > lim) range = lim & ~0xFFFFull;
        return gmem_buf_hi ? (VkDescriptorBufferInfo){gmem_buf_hi, 0, range} : (VkDescriptorBufferInfo){gmem_buf, maxwell_gmem_split_at, range};
    }
    static uint32_t zero[1024];
    VkSpan z = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){z.buf, z.off, sizeof zero};
}

// (Windows) before a stage's set is written: make sure the heap import exists, with the sparse heap the pieces its shader
// may read or write resident. Those are the pointers it finds in c0's tables (cbuf_info): its storage buffers, and a
// compute shader's constant buffers where they aren't copied (gsnap_cs_prepare). The descriptor path (exec_desc.c)
// calls this first.
#ifdef _WIN32
// The pieces a shader reads or stores to. One that can't be had leaves it reading zeros, and its stores lost (vertices
// and constants are copied then). They make room: the pieces unused for a few frames go with this list, the longest
// unused first, and it is asked for again once the GPU is past it, instead of half a second later.
static void gmem_sparse_want_stage(uint64_t addr, uint64_t end) {
    static uint64_t last;
    uint64_t now = renderer_present_count();
    if (gmem_sparse_want(addr, end) || (last && now - last < 10)) return;
    last = now;
    gmem_sparse_retry = now + 4;
    uint64_t got = gmem_sparse_drop(16ull << 20, 4);
    static int logged;
    if (logged++ < 20) LOG("[vk] sparse guest heap: no memory for what a shader uses: it reads zeros; %u KB let go for it (frame %llu)\n",
                           (unsigned)(got >> 10), (unsigned long long)now);
}

void vk_exec_gmem_stage_prepare(int stage, ShaderInfo *si) {
    if (!si->uses_gmem) return;
    (void)gmem_info();
    if (!gmem_sparse || stage < 0 || stage > 5) return;
    uint32_t cbufs = stage != 5 ? 0 : si->cbuf_rows_all & 1 ? 0xffff : (uint32_t)(si->cbuf_rows[0][0] >> 0x21) & 0xffff;
    bool any = false;
    for (int i = 0; i < 16; i++) {
        Range r = st.sbuf[stage][i], u = cbufs >> i & 1 && !gsnap_cs.addr[i] ? st.ubuf[5][i] : (Range){0};
        if (r.addr && r.size <= gmem_size) any = true, gmem_sparse_want_stage(r.addr, r.addr + r.size + GMEM_SPARSE_PAST);
        if (u.addr && u.size <= gmem_size) any = true, gmem_sparse_want_stage(u.addr, u.addr + u.size + GMEM_SPARSE_PAST);
        any |= gsnap_cs.addr[i] != 0 && stage == 5;
    }
    static bool warned;
    if (!any && !warned) {
        warned = true;
        LOG("[vk] shader %llx uses guest memory without a storage buffer bound: it reads zeros\n",
            (unsigned long long)st.program->stages[stage].code_addr);
    }
}
#endif

// Vertex / index data read in place from the imported guest heap (renderer.m bind_guest does the same with
// g_guest_buffer): no per-draw copy, no index scan for the copy size. The game fences its CPU writes as on the
// Switch. Falls back to copies outside the heap or without the import; SAVAGEWIND_VK_COPY_VERTICES=1 forces copies.
static bool gsnap_verts(void);
static uint64_t gsnap_verts_max(void);
static bool guest_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    static int copy = -1;
    if (copy < 0) copy = getenv("SAVAGEWIND_VK_COPY_VERTICES") != NULL;
    if (copy || addr < HEAP_BASE) return false;
    if (!gmem_mapped && addr + size > HEAP_BASE + gmem_size && kernel_heap_size() != gmem_tried) { gmem_tried = kernel_heap_size(); gmem_info(); }
    if (!gmem_buf || addr + size > HEAP_BASE + gmem_size) return false;
#ifdef _WIN32
    if (gmem_sparse && !gmem_sparse_want(addr, addr + size)) return false;
#endif
    *buf = gmem_buf;
    *off = addr - HEAP_BASE;
    if (gmem_buf_hi && *off + size > maxwell_gmem_split_at) {
        if (*off < maxwell_gmem_split_at) return false;  // (in both imports: copied)
        *buf = gmem_buf_hi;
        *off -= maxwell_gmem_split_at;
    }
    return true;
}

// ---- shaders that store to global memory, and the CPU's copies of guest memory
// A shader with STG writes guest memory (the imported heap) on the GPU, while this thread goes on copying guest memory
// for later draws and dispatches (constant buffers; vertices and indices outside the heap). Run on the GPU while the
// rest of its list was translated, such a shader wrote memory being copied, the copy came out half-written, and the
// GPU faulted on a write (~1 world load in 7). So the rest of such a list went to the GPU in one piece at its end: in
// BOTW's open world ~10 compute dispatches a frame store results this way, the first ~100 draws into the frame, and
// the GPU sat idle until the whole frame was translated (~10 ms) and then rendered it (~8 ms), while the game waits
// for that frame's fence early in the next one.
// Now the memory such a shader may write - its storage buffers - goes into a set of ranges (they come back frame after
// frame). A constant buffer in it is read in place from the imported heap, as the console's GPU reads it (after the
// shader: each pass starts with a full barrier), not copied. Any other CPU copy of memory in the set (vertices or
// indices outside the heap, a constant buffer that can't be bound in place) first waits for the GPU to finish what
// was submitted. The list goes on to the GPU in pieces. A storing shader without storage buffers (it writes through
// other pointers), or a full set, holds the rest of its list as before.
// SAVAGEWIND_VK_GMEM_HOLD=1: hold after every storing shader (as before).
#define GW_MAX 4096
static struct { uint64_t lo, hi; } gw[GW_MAX];  // sorted, disjoint, not touching
static int ngw;
static uint64_t gw_lo = ~0ull, gw_hi;  // (bounds of the set: most reads are nowhere near it)

static int gw_find(uint64_t addr) {  // the first range ending after addr
    int a = 0, b = ngw;
    while (a < b) {
        int m = (a + b) / 2;
        if (gw[m].hi <= addr) a = m + 1; else b = m;
    }
    return a;
}

// The set changes rarely (it lasts the boot) while the same buffers are looked up every frame: answers are kept by
// range, until the set changes (gw_gen). The search was 3% of the render thread's time (4 cores, Rito).
// SAVAGEWIND_VK_NO_GW_MEMO=1: search every time.
uint32_t gw_gen = 1;
static bool gw_overlaps_exact(uint64_t lo, uint64_t hi);

// A bit a 1 MB block of the set (cpuopts bit 128), so that the many lookups nowhere near it end on one load. The
// bounds above take the reads outside [gw_lo, gw_hi), but the set's ranges lie all over the heap (the storage buffers
// of the compute passes) and so did the bounds: in a profile capture gw_overlaps, gw_ubo_copied and the memo
// of gw_check were 0.32 ms a frame of the queue thread, most of it on reads that answered "no". The bitmap is hashed
// by block number (4096 bits: the 4 GB the heap holds, one bit each), so a block that shares a bit with one in the set
// is asked of the exact search; no bit ever clears before the set does. A range wider than 8 blocks is always asked.
#define GW_BLOCK_SHIFT 14
#define GW_BLOCK_BITS 262144
static uint64_t gw_blocks[GW_BLOCK_BITS / 64];
static inline bool gw_maybe(uint64_t lo, uint64_t hi) {  // false: no range of the set overlaps [lo, hi)
    if (!ngw || hi <= gw_lo || lo >= gw_hi) return false;
    if (hi <= lo) return true;  // (empty or wrapped: the exact search answers)
    uint64_t b0 = lo >> GW_BLOCK_SHIFT, b1 = (hi - 1) >> GW_BLOCK_SHIFT;
    if (b1 - b0 >= 8) return true;
    for (uint64_t b = b0; b <= b1; b++)
        if (gw_blocks[(b & (GW_BLOCK_BITS - 1)) >> 6] >> (b & 63) & 1) return true;
    return false;
}
static void gw_blocks_add(uint64_t lo, uint64_t hi) {  // the blocks of a range just put in the set
    uint64_t b0 = lo >> GW_BLOCK_SHIFT, b1 = hi > lo ? (hi - 1) >> GW_BLOCK_SHIFT : b0;
    if (b1 - b0 >= GW_BLOCK_BITS) { memset(gw_blocks, 0xff, sizeof gw_blocks); return; }
    for (uint64_t b = b0; b <= b1; b++) gw_blocks[(b & (GW_BLOCK_BITS - 1)) >> 6] |= 1ull << (b & 63);
}
static inline bool gw_overlaps(uint64_t lo, uint64_t hi) {
    if ((vk_cpu_opts() & 128) && !gw_maybe(lo, hi)) return false;
    return gw_overlaps_exact(lo, hi);
}
static bool gw_overlaps_exact(uint64_t lo, uint64_t hi) {
    if (!ngw || hi <= gw_lo || lo >= gw_hi) return false;
    static struct { uint64_t lo, hi; uint32_t gen; bool r; } memo[1024];
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_VK_NO_GW_MEMO") == NULL;
    uint32_t k = (uint32_t)(((lo >> 6) ^ (hi >> 4)) * 0x9E3779B1u) >> 22;
    if (on && memo[k].gen == gw_gen && memo[k].lo == lo && memo[k].hi == hi) return memo[k].r;
    int i = gw_find(lo);
    bool r = i < ngw && gw[i].lo < hi;
    memo[k].lo = lo, memo[k].hi = hi, memo[k].gen = gw_gen, memo[k].r = r;
    return r;
}
bool vk_gpu_stores_to(uint64_t lo, uint64_t hi) { return gw_overlaps(lo, hi); }  // (textrack.c: never protected there)

static bool gw_add(uint64_t lo, uint64_t hi) {  // false: no room
    int i = gw_find(lo);
    if (i < ngw && gw[i].lo <= lo && hi <= gw[i].hi) return true;  // (already in)
    gw_gen++;
    tex_track_gpu_range(lo, hi);  // (opt tex_track: a shader's store doesn't trap: textures there are sampled again)
    if (i > 0 && gw[i - 1].hi == lo) i--;  // (touching on the left: merge)
    int j = i;
    while (j < ngw && gw[j].lo <= hi) j++;  // [i, j): overlapping or touching
    if (j == i && ngw == GW_MAX) return false;
    if (j > i) {
        if (gw[i].lo < lo) lo = gw[i].lo;
        if (gw[j - 1].hi > hi) hi = gw[j - 1].hi;
        memmove(&gw[i + 1], &gw[j], (ngw - j) * sizeof gw[0]);
        ngw -= j - i - 1;
    } else {
        memmove(&gw[i + 1], &gw[i], (ngw - i) * sizeof gw[0]);
        ngw++;
    }
    gw[i].lo = lo;
    gw[i].hi = hi;
    if (lo < gw_lo) gw_lo = lo;
    if (hi > gw_hi) gw_hi = hi;
    gw_blocks_add(lo, hi);
    return true;
}

// The storage ranges of the storing shaders recorded lately, with the submission each went in. vdyn (below) copies
// a small vertex fetch at translation in a region it marked for the CPU's writes, before the GPU runs a shader recorded
// ahead of it in the same list. The particles of a sword's hit effect (a sneak strike, a flurry rush) are written by
// such shaders, each storing exactly the vertices drawn next (16 - 448 bytes), in the ring vdyn marked for the CPU's
// writes to other effects: the copy held stale vertices and the effect's streaks came out broken into dashes (#1574;
// fine in Alpha 6, before #1346's sampling at every frame marked the region). A fetch that a storing shader not yet
// done writes in full is read in place, after it on the GPU. (Waiting for the GPU before such copies instead: ~13 waits
// a frame in the rain, a quarter of the frame rate lost uncapped on an RTX 3060.)
#define GW_RECENT 1024  // (by the store's start: fetch and store start at the same address)
static struct { uint64_t lo, hi, seq; } gw_recent[GW_RECENT];
static inline uint32_t gw_recent_slot(uint64_t lo) { return (uint32_t)((lo >> 4) * 0x9E3779B1u) >> 22; }
// A storing shader not yet done on the GPU writes all of [lo, hi): one whose storage range starts at lo. (Render
// thread.) The driver is asked how far the GPU is only for a store of a submission already handed over and not yet
// seen done: vkGetSemaphoreCounterValue is a system call on Linux (RADV), and asked for every such fetch it cost the
// Steam Deck's render thread ~3 ms a frame at Hyrule Castle (87 -> 74 fps). A store of the list being recorded is
// pending; one at or before the last completed value seen is done (the counter only grows).
static inline bool gw_pending_covers(uint64_t lo, uint64_t hi) {
    const __typeof__(gw_recent[0]) *e = &gw_recent[gw_recent_slot(lo)];
    if (e->lo != lo || hi > e->hi) return false;
    if (e->seq >= vk_pending_seq()) return true;
    static uint64_t done;
    if (e->seq <= done) return false;
    done = vk_completed_seq();
    return e->seq > done;
}

static void gsnap_gpu_note(int stage);
void gw_note(int stage) {  // a shader of this stage that stores to global memory was recorded
    if (gsnap_mode()) gsnap_gpu_note(stage);  // (the GPU data list is read only by the copies: gsnap on)
    barr.vtx_hazard = true;  // (the next pass's vertex stage may read it)
    if (gmem_none) return;  // (its stores go nowhere: no draw has anything of theirs to wait for, #1375)
    static int hold = -1;
    if (hold < 0) hold = getenv("SAVAGEWIND_VK_GMEM_HOLD") != NULL;
    if (barr.chunk_hold) return;  // (the rest of the list goes in one piece anyway)
    bool ok = !hold;
    int n = 0;
    for (int i = 0; i < 16 && ok; i++) {
        Range r = st.sbuf[stage][i];
        if (!r.addr || !r.size) continue;
        ok = gw_add(r.addr, r.addr + r.size);
#ifdef _WIN32
        if (g_vk.heap_mirror) gmem_mirror_store(r.addr, r.addr + r.size);
#endif
        n++;
        uint32_t k = gw_recent_slot(r.addr);
        gw_recent[k].lo = r.addr, gw_recent[k].hi = r.addr + r.size, gw_recent[k].seq = vk_pending_seq();
    }
    if (!ok || !n) { barr.chunk_hold = true; hc_all_stale = true; stat_gw_holds++; tex_track_gpu_unknown(); }
}

// A constant buffer bound in place (in the set, in the heap, aligned for a uniform buffer descriptor), or false.
bool gw_ubo_direct(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    if (!gw_overlaps(addr, addr + size) || addr % g_vk.props.limits.minUniformBufferOffsetAlignment) return false;
    VkBuffer b;
    VkDeviceSize off;
    if (!guest_direct(addr, size, &b, &off)) return false;
    *out = (VkDescriptorBufferInfo){b, off, size};
    return true;
}

// Constant buffers read by the GPU in place, from the imported heap, instead of a copy per command list (guest_copy:
// about a tenth of the render thread at Rito). On an integrated GPU that memory is the GPU's own, so the reads cost
// what the copy's would, and the copy goes. A discrete GPU reads them across PCIe, a little GPU time (RTX 3060 at the
// castle, 1280x720: 4.5 -> 4.95 ms) for render thread time (7.6 -> 7.2 ms): where the CPU has 4 cores or fewer to run
// the game on, the render thread is the limit and it pays off (4 cores: Rito 84 -> 95 fps, the castle 129 -> 141).
// Read through the heap copy in video memory instead (guest_fetch) was slower on both sides. The game writes the next frame's constants while the GPU draws this one,
// as on the Switch, whose GPU also reads them in place: it keeps them apart and waits on its fences before it
// reuses them, and those fences come back once our GPU is done. What stays a copy: ranges UpdateUniformBuffer writes
// inside a list (uubt: draws before the update must not see it).
// Not with the GPU overlap (gpu_overlap, the default): its fence waits come one frame late, so the game rewrites
// constants the GPU has yet to read, which it can only do while they are copied. In place under it, the world turned
// magenta or white and textures flickered (#332: Vega 7 RADV with the recorder off every time, an RTX 3060 1 boot in 3).
// The overlap is worth more than the in-place reads (4 cores, 720p: in place without it 112 / 90 / 110 fps at the
// plateau / Rito / the castle, copies with it 125 / 96 / 141).
// SAVAGEWIND_VK_UBO_DIRECT=0/1: off / on whatever the GPU (on a discrete GPU the reads cross PCIe; with the overlap,
// wrong constants now and then).
// SAVAGEWIND_VK_UBO_CHECK=1: each direct range hashed when bound and again once its submission is done, mismatches
// counted (the CPU wrote it while the GPU could still read it; a write after the GPU finished counts too).
int ubo_direct_on = -1;
static int ubo_check;
#define UBOC_N 65536
static struct { uint64_t addr, size, hash, seq; } uboc[UBOC_N];
static uint64_t uboc_w, uboc_r, uboc_bad, uboc_n, uboc_lost, uboc_sub_bad, uboc_sub_n, uboc_s;
void ubo_check_submit(uint64_t seq) {  // (before submission seq goes to the GPU) its ranges hashed again: a change here is certain
    if (!ubo_check) return;
    if (uboc_s < uboc_r) uboc_s = uboc_r;
    for (; uboc_s < uboc_w && uboc[uboc_s % UBOC_N].seq <= seq; uboc_s++) {
        __typeof__(uboc[0]) *e = &uboc[uboc_s % UBOC_N];
        uboc_sub_n++;
        if (hash_words(0x9E3779B97F4A7C15ull, (const void *)(uintptr_t)e->addr, e->size) != e->hash) uboc_sub_bad++;
    }
}
static void ubo_check_add(uint64_t addr, uint64_t size) {
    if (uboc_w - uboc_r >= UBOC_N) { uboc_lost++; return; }
    __typeof__(uboc[0]) *e = &uboc[uboc_w++ % UBOC_N];
    e->addr = addr, e->size = size, e->seq = vk_pending_seq();
    e->hash = hash_words(0x9E3779B97F4A7C15ull, (const void *)(uintptr_t)addr, size);
}
void ubo_check_done(bool report) {  // (the stats line) the ranges whose submissions are done, hashed again
    if (!ubo_check) return;
    uint64_t done = vk_completed_seq();
    for (; uboc_r < uboc_w && uboc[uboc_r % UBOC_N].seq <= done; uboc_r++) {
        __typeof__(uboc[0]) *e = &uboc[uboc_r % UBOC_N];
        uboc_n++;
        if (hash_words(0x9E3779B97F4A7C15ull, (const void *)(uintptr_t)e->addr, e->size) != e->hash) uboc_bad++;
    }
    if (report) LOG("[vk] constant buffers in place: %llu checked, %llu changed before their submission was seen done, %llu not checked; at submission %llu checked, %llu changed\n",
                    (unsigned long long)uboc_n, (unsigned long long)uboc_bad, (unsigned long long)uboc_lost,
                    (unsigned long long)uboc_sub_n, (unsigned long long)uboc_sub_bad);
}
bool ubo_direct(uint64_t addr, uint64_t size, VkDescriptorBufferInfo *out) {
    if (ubo_direct_on < 0) {
        const char *e = getenv("SAVAGEWIND_VK_UBO_DIRECT");
        bool igpu = g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        ubo_direct_on = e ? atoi(e) != 0 : (igpu || plat_cpu_count() <= 4) && !gpu_overlap();
        ubo_check = getenv("SAVAGEWIND_VK_UBO_CHECK") != NULL;
        LOG("[vk] constant buffers: %s%s\n", ubo_direct_on ? "read in place" : "copied per list (SAVAGEWIND_VK_UBO_DIRECT=1: in place)",
            ubo_direct_on && ubo_check ? ", checked" : "");
    }
    if (!ubo_direct_on || addr % g_vk.props.limits.minUniformBufferOffsetAlignment) return false;
    for (int i = 0; i < nuub; i++)
        if (addr < uubt[i].hi && uubt[i].lo < addr + size) return false;
    VkBuffer b;
    VkDeviceSize off;
    if (!guest_direct(addr, size, &b, &off)) return false;
    *out = (VkDescriptorBufferInfo){b, off, size};
    stat_ubo_direct++;
    if (ubo_check) ubo_check_add(addr, size);
    return true;
}

static bool gw_ubo_copied(int stage, uint32_t cbuf_mask) {  // a constant buffer the stage reads would be copied from the set
    for (uint32_t m = cbuf_mask >> 3; m; m &= m - 1) {  // (cbuf k is bound slot k - 3)
        int i = __builtin_ctz(m);
        if (i >= 18) break;
        Range r = st.ubuf[stage][i];
        uint64_t size = r.size ? (r.size > 0x10000 ? 0x10000 : r.size) : 0x10000;
        VkDescriptorBufferInfo d;
        if (r.addr && gw_overlaps(r.addr, r.addr + size) && !gw_ubo_direct(r.addr, size, &d)) return true;
    }
    return false;
}

// Whether any constant buffer a stage reads is in or near the set (cpuopts bit 128): the cheap form of gw_ubo_copied's
// loop, bitmap only. False: none overlaps, so none is copied from the set (the answer needs no memo).
static inline bool gw_ubo_near(int stage, uint32_t cbuf_mask) {
    for (uint32_t m = cbuf_mask >> 3; m; m &= m - 1) {
        int i = __builtin_ctz(m);
        if (i >= 18) break;
        Range r = st.ubuf[stage][i];
        uint64_t size = r.size ? (r.size > 0x10000 ? 0x10000 : r.size) : 0x10000;
        if (r.addr && gw_maybe(r.addr, r.addr + size)) return true;
    }
    return false;
}

// Before a draw's or dispatch's copies (and before its pass begins): copies of memory in the set wait for the GPU.
// cbufs[stage]: the constant buffers each stage reads (ShaderInfo.cbuf_mask; 0: none).
void gw_check(const uint32_t cbufs[6], bool vertices, uint64_t iaddr, uint64_t isize) {
    if (!ngw) return;
    static uint64_t chk_vbuf_gen, chk_vbuf_gw, chk_ubuf_gen[6], chk_ubuf_gw[6], chk_ubuf_gc[6];
    static uint32_t chk_cbuf_mask[6];
    uint64_t gc = __atomic_load_n(&gcopy_gen, __ATOMIC_RELAXED);
    int opts = vk_cpu_opts();
    bool wait = false;
    for (int s = 0; s < 6 && !wait; s++) {
        uint32_t m = cbufs[s];
        if (!m) {
            if (s == 1 && !(cbufs[2] | cbufs[3] | cbufs[4] | cbufs[5])) break;
            continue;
        }
        if ((opts & 128) && !gw_ubo_near(s, m)) {
            if (s == 1 && !(cbufs[2] | cbufs[3] | cbufs[4] | cbufs[5])) break;
            continue;
        }
        if (chk_ubuf_gen[s] == ubuf_gen[s] && chk_ubuf_gw[s] == gw_gen && chk_ubuf_gc[s] == gc && (chk_cbuf_mask[s] & m) == m) {
            if (s == 1 && !(cbufs[2] | cbufs[3] | cbufs[4] | cbufs[5])) break;
            continue;
        }
        wait = gw_ubo_copied(s, m);
        if (!wait) {
            if (chk_ubuf_gen[s] != ubuf_gen[s] || chk_ubuf_gw[s] != gw_gen || chk_ubuf_gc[s] != gc) {
                chk_ubuf_gen[s] = ubuf_gen[s]; chk_ubuf_gw[s] = gw_gen; chk_ubuf_gc[s] = gc; chk_cbuf_mask[s] = m;
            } else {
                chk_cbuf_mask[s] |= m;
            }
        }
        if (s == 1 && !(cbufs[2] | cbufs[3] | cbufs[4] | cbufs[5])) break;
    }
    VkBuffer b;
    VkDeviceSize off;
    // (the overlap first: it is rarely there, and guest_direct is the dearer of the two)
    if (vertices && !wait && (chk_vbuf_gen != vbuf_gen || chk_vbuf_gw != gw_gen)) {
        for (int i = 0; i < 16 && !wait; i++) {
            Range v = st.vbuf[i];
            uint64_t n = v.size ? v.size : 256;
            if (v.addr && gw_overlaps(v.addr, v.addr + n)) wait = !guest_direct(v.addr, n, &b, &off);
        }
        if (!wait) { chk_vbuf_gen = vbuf_gen; chk_vbuf_gw = gw_gen; }
    }
    if (iaddr && !wait && gw_overlaps(iaddr, iaddr + isize)) wait = !guest_direct(iaddr, isize, &b, &off);
    if (!wait) return;
    stat_gw_waits++;
    vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    vk_wait_seq(submit_seq);
    guest_copy_flush();  // (the list's shared copies may hold what was there before)
}

// ---- vertices and indices from a copy of the heap in video memory (discrete GPUs, Windows)
// The imported heap is system memory on a discrete GPU, so every draw fetched its vertices and indices across PCIe.
// Now they come from a device-local copy of the heap holding the geometry pages: the 4K pages vertex and index
// fetches read (hc_geo). Before each list, the ones the CPU wrote since (Windows' write watch, plat_written_pages)
// and the ones fetched for the first time are copied over from the import, on the GPU, ahead of the list's draws.
// A fetch from pages the copy doesn't hold as they are now reads the import in place, as before, and its pages join
// the next list's copy. What shaders store to (the gw set) is always read in place; CPU writes during a list
// (UpdateUniformBuffer, CopyBufferToBuffer, readbacks) take their pages out of the copy until the next one.
// Write-watch queries cover only spans around the geometry pages held. One that resets (GetWriteWatch with
// WRITE_WATCH_FLAG_RESET) costs ~10-15 us a call and ~1 us a MB it covers; one that only looks, ~0.6 us a call. So
// the spans hug the geometry (up to 128 of them: ~140 MB for BOTW's ~50 MB), each is looked at first, and only the
// ones written since (~8 a list) are queried and reset: 0.33 ms a list instead of 0.54 (6 spans over ~450 MB).
// SAVAGEWIND_VK_HEAP_COPY_SPANS=<n>: at most n spans; SAVAGEWIND_VK_HEAP_COPY_PEEK=0: every span queried and reset.
// Two shapes. One buffer the heap's size, made at once: only with SAVAGEWIND_VK_HEAP_COPY=1 now. It was the shape of
// cards with room for the whole heap and 4 GB besides it (8 GB and up), but the 3120 MB of video memory are also
// 3120 MB of the process's commit charge (NVIDIA's Windows driver backs video memory with committed, untouched system
// memory; AMD's too), which a PC with 8 GB of RAM cannot cover: private bytes 8348 MB against 5868 MB in chunks at the
// Great Plateau (RTX 3060, 1080p), with the same frame rate in 4 views at 1080p and 1440p (within the 3% between runs).
// The default on every discrete card: the heap in chunks of HC_CHUNK_MB, each a buffer of its own
// made where geometry is first fetched - on a thread of their own (hc_maker: a block of video memory can take
// milliseconds), live from the list after - while the video memory in use (VK_EXT_memory_budget: the process's;
// else VMA's count) stays within the plan: the smaller of the budget and 90% of the video memory, less HC_RESERVE_MB
// for the game's own growth. A fetch inside one live chunk binds that chunk's buffer at its offset in it; one across a
// chunk's edge, or in a chunk not made (over the plan), reads the import in place as before. Every HC_LOOK lists:
// over the plan (the game's own memory grew), the least fetched live chunk goes (destroyed once the GPU is past it);
// within it, chunks refused before may be made; and a chunk the GPU read in place much more than the least fetched
// live one takes its place. BOTW's geometry (25-56 MB of the 3120 MB heap) sat in 17-20 chunks of 32 MB (~0.6 GB) in
// every place tried, with ~1 fetch a list across a chunk's edge.
// Without a write watch (Linux: PAGEMAP_SCAN's write protection makes amdgpu wait for the GPU, as the heap is imported
// as its user memory): the game's own flushes tell what it wrote (hc_soft, below).
// Off on integrated GPUs (the import is already their memory), and with SAVAGEWIND_VK_HEAP_COPY=0. With no guest heap to
// read in place (gmem_none, any GPU) it is filled through the upload ring: what it doesn't hold is copied for every list
// (87 MB a frame in Kakariko).
// (=1: one buffer whatever the room, =2: chunks whatever the room). SAVAGEWIND_VK_HEAP_COPY_BUDGET_MB=<n>: plan for a
// card of n MB of video memory (the shape, the chunks' plan and size: a smaller card simulated). _CHUNK_MB=<n>: the
// chunk size (a power of 2, 4-1024). SAVAGEWIND_VK_HEAP_COPY_LOG=<lists>: what was copied, every that many lists.
// (Approach from Demetter's fork, savagewind-native-28oct; reimplemented; chunks ours.)
#define HC_PAGE 4096ull
#define HC_SPANS_MAX 256
#define HC_MAXCH 1024
#define HC_CHUNK_MB 32
// Where the plan less HC_RESERVE_MB is lower, the plan is the point textures.c starts letting images go
// (VRAM_TRIM_TARGET of the budget) less one VMA block (vram_block_size): the copy takes what the textures leave and
// keeps a block's room for the game's own growth under that point. An MX350 (1669 MB budget, blocks of 64 MB): 1157 MB
// was about what the game's own blocks hold once loaded - after a load peak (a shrine entered from the open world) they
// stayed over it, every chunk went and none fitted again, the geometry read in place (scene pass 2.7 -> 12 ms, 57 -> 33
// fps) - and the plan is 1355 MB now. Budgets over ~1.7 GB with 256 MB blocks keep the reserve's plan.
// Cards of VRAM_SMALL_HEAP or less: chunks of HC_CHUNK_SMALL_MB. BOTW's geometry is scattered over the heap: in 32 MB
// chunks it took 17-20 of them (~600 MB), in 8 MB chunks 33-44 (~260-350 MB).
#define HC_CHUNK_SMALL_MB 8
#define HC_RESERVE_MB 512
#define HC_LOOK 120
enum { HC_NONE, HC_WANT, HC_MAKING, HC_MADE, HC_LIVE, HC_DYING, HC_OVER };  // a chunk's state
typedef struct {
    VkBuffer buf;
    VmaAllocation mem;
    _Atomic int state;       // HC_*: HC_MAKING -> HC_MADE / HC_OVER by hc_maker, every other change by this thread
    uint64_t fetches, missed;  // fetches from it / in place for want of it, since the last look
    uint64_t dead_seq;         // (HC_DYING) destroyed once this submission completes
} HcChunk;
static int hc_state = -1;  // -1: not decided yet, 0: off, 1: one buffer, 2: chunks
static HcChunk hc_ch[HC_MAXCH];
static int hc_nch;              // chunks the heap spans (one buffer: 1); 0: no copy
static unsigned hc_shift;       // a heap offset's chunk: offset >> hc_shift
static uint64_t hc_vram;        // video memory planned for (the device's, or SAVAGEWIND_VK_HEAP_COPY_BUDGET_MB)
static uint64_t hc_size;          // bytes of the heap it mirrors (gmem_size when made)
static uint64_t *hc_geo, *hc_ok;  // a bit per page: geometry / held by the copy as it is now
static size_t hc_words;
static uint64_t *hc_pages;  // (written pages, plat_written_pages)
static size_t hc_pages_max;
static struct { uint64_t lo, hi; } hc_span[HC_SPANS_MAX];  // heap offsets the write-watch queries cover
static int hc_nspans, hc_spans_cap = 128;  // (SAVAGEWIND_VK_HEAP_COPY_SPANS)
static bool hc_geo_new;  // pages became geometry (or their chunk live) since the spans were made
static bool hc_want_any, hc_dying_any;
static uint64_t hc_lists;  // (chunks: lists since made, for HC_LOOK)
static uint64_t hc_stat_lists, hc_stat_bytes, hc_stat_runs, hc_stat_inplace, hc_stat_mirror, hc_stat_query_ns, hc_stat_written;
static uint64_t hc_stat_edge, hc_stat_nochunk, hc_made_total, hc_dropped_total, hc_stat_resets;
static pthread_mutex_t hc_make_lock = PTHREAD_MUTEX_INITIALIZER;  // (hc_maker making a chunk; hc_free waits for it)
static pthread_cond_t hc_make_cond = PTHREAD_COND_INITIALIZER;
static bool hc_make_req, hc_maker_up;
static uint64_t hc_gen;  // (under hc_make_lock) bumped by hc_free: a chunk made for the copy before is destroyed

// ---- (hc_soft) the copy kept by the game's flushes, where the system has no write watch
// The game flushes what it wrote for the GPU to see it (nvnMemoryPoolFlushMappedRange, nvnBufferFlushMappedRange), or
// wrote it before it made the memory pool. Those flushes are the write watch here. What it writes every frame without a
// flush (effects' vertices) lies in GPU_UNCACHED pools, always read in place: a tiny part of the geometry fetched.
// Checked on Windows against the write watch, and by comparing what was drawn over five places: 1 fetch in 7.5 million
// drew a page that had changed. A page joins the copy only once it stayed the same for HC_SOFT_WAIT lists, a few held
// pages a list are compared with what was copied, and one found changed leaves the copy, each time for longer.
// RTX 3060, 1440p, three places: 96 / 90 / 93 fps with no copy, 180 / 149 / 146 with this, 173 / 152 / 150 with the
// write watch (#1327).
// SAVAGEWIND_VK_HEAP_COPY_SOFT=1: this instead of the write watch (Windows, to test it).
// A pool made CPU_UNCACHED is written with no flush at all, and most of the geometry held lies in such pools (~6000 of
// ~7400 pages at the Great Plateau): the held pages compared a list went round all of them in ~150 lists. The Hero's
// Path's vertices lie in two of them: written when the path is turned on, held 16 lists later, and written again as the
// map pans, they were drawn where the map had been for a second or two at 144 fps, longer at lower rates, then snapped
// into place when the round came to them (#1512). A page of such a pool is young for HC_SOFT_YOUNG lists after it joins,
// and the young ones are compared every list first (HC_SOFT_YOUNG_LOOKS at most): what the game writes soon after it
// wrote it before leaves the copy at the next list, and a page that keeps changing stays out longer each time.
#define HC_SOFT_WAIT 16
#define HC_SOFT_HASHES 256  // (pages hashed a list at most to join, ~0.2 ms)
#define HC_SOFT_LOOKS 48    // (held pages compared a list)
#define HC_SOFT_YOUNG 2048       // (lists a page of a CPU_UNCACHED pool stays young once it joined)
#define HC_SOFT_YOUNG_LOOKS 128  // (young pages compared a list at most, ~0.1 ms)
#define HC_SOFT_YOUNG_MAX 16384
#define HC_SOFT_PAGES (HEAP_MAX_LARGEST / HC_PAGE)
static int hc_soft = -1;
static _Atomic uint8_t hs_pool[HC_SOFT_PAGES];            // (1: in a pool whose CPU writes are flushed, 2: CPU_UNCACHED)
static _Atomic uint64_t hs_flushed[HC_SOFT_PAGES / 64];  // (a bit per page flushed since the last list)
static struct HsPage { uint32_t hash, due; uint8_t fails, known, young; } *hs_page;  // (known: joined before: a flush copies it again at once)
static struct { uint32_t page, until; } *hs_young;  // (the young pages, young until that list)
static size_t hs_nyoung, hs_young_at;
static uint32_t hs_now;
static size_t hs_look;
static uint64_t hs_stat_bad, hs_stat_joined;

static bool hc_soft_on(void) {
    if (hc_soft < 0) {
        const char *e = getenv("SAVAGEWIND_VK_HEAP_COPY_SOFT");
        hc_soft = e ? atoi(e) != 0 : plat_any_written(HEAP_BASE, HC_PAGE) < 0;
    }
    return hc_soft;
}

void backend_pool_written(uint64_t addr, uint64_t size) {
    if (!hc_soft_on() || !size || addr < HEAP_BASE || addr + size > HEAP_BASE + HEAP_MAX_LARGEST) return;
    uint64_t p0 = (addr - HEAP_BASE) / HC_PAGE, p1 = (addr + size - 1 - HEAP_BASE) / HC_PAGE;
    for (uint64_t w = p0 >> 6; w <= p1 >> 6; w++) {
        uint64_t m = ~0ull;
        if (w == p0 >> 6) m &= ~0ull << (p0 & 63);
        if (w == p1 >> 6) m &= ~0ull >> (63 - (p1 & 63));
        atomic_fetch_or_explicit(&hs_flushed[w], m, memory_order_release);
    }
}

void backend_pool_created(uint64_t addr, uint64_t size, uint32_t flags) {
    if (!hc_soft_on() || !size || addr < HEAP_BASE || addr + size > HEAP_BASE + HEAP_MAX_LARGEST) return;
    uint8_t v = (flags & 0x10) ? 0 : (flags & 0x2) ? 2 : 1;  // (GPU_UNCACHED, CPU_UNCACHED)
    for (uint64_t p = (addr - HEAP_BASE) / HC_PAGE; p <= (addr + size - 1 - HEAP_BASE) / HC_PAGE; p++)
        atomic_store_explicit(&hs_pool[p], v, memory_order_relaxed);
    backend_pool_written(addr, size);
}

static uint32_t hs_hash(uint64_t p) {
    uint64_t h = hash_words(0x9E3779B97F4A7C15ull, (const void *)(uintptr_t)(HEAP_BASE + p * HC_PAGE), HC_PAGE);
    return (uint32_t)(h ^ h >> 32);
}

static void hs_fail(struct HsPage *g, uint32_t h) {  // it changed with no flush: out for longer each time
    if (g->fails < 12) g->fails++;
    *g = (struct HsPage){h, hs_now + ((uint32_t)HC_SOFT_WAIT << g->fails), g->fails, 0};
}

// (a list begins) flushed pages leave the copy, and so do the held ones found changed
static void hc_soft_begin(void) {
    if (!hs_page) hs_page = calloc(HC_SOFT_PAGES, sizeof *hs_page);
    hs_now++;
    for (size_t w = 0; w < hc_words; w++)
        if (hc_geo[w] && atomic_load_explicit(&hs_flushed[w], memory_order_relaxed)) {
            uint64_t f = atomic_exchange_explicit(&hs_flushed[w], 0, memory_order_acquire);
            hc_ok[w] &= ~f;
            for (f &= hc_geo[w]; f; f &= f - 1) {  // (memory used again: the write before this flush was no miss)
                struct HsPage *g = &hs_page[w * 64 + (size_t)__builtin_ctzll(f)];
                if (g->fails) *g = (struct HsPage){0};
            }
        }
    for (int left = HC_SOFT_YOUNG_LOOKS; left > 0 && hs_nyoung; left--) {
        if (hs_young_at >= hs_nyoung) hs_young_at = 0;
        uint32_t p = hs_young[hs_young_at].page;
        size_t w = p / 64;
        int b = (int)(p % 64);
        struct HsPage *g = &hs_page[p];
        bool look = w < hc_words && hc_ok[w] >> b & 1 && (int32_t)(hs_young[hs_young_at].until - hs_now) > 0;
        uint32_t h = look ? hs_hash(p) : 0;
        if (look && (h == g->hash || atomic_load_explicit(&hs_flushed[w], memory_order_acquire) >> b & 1)) {
            hs_young_at++;
            continue;
        }
        if (look) {  // (changed with no flush)
            hs_fail(g, h);
            hc_ok[w] &= ~(1ull << b);
            hs_stat_bad++;
        }
        g->young = 0;  // (out of the copy, grown up or just failed: off the list)
        hs_young[hs_young_at] = hs_young[--hs_nyoung];
    }
    int left = HC_SOFT_LOOKS;
    for (size_t n = 0; n < hc_words && left > 0; n++, hs_look++) {
        size_t w = hs_look % hc_words;
        for (uint64_t m = hc_ok[w]; m; m &= m - 1) {
            int b = __builtin_ctzll(m);
            uint64_t p = (uint64_t)w * 64 + (uint64_t)b;
            uint32_t h = hs_hash(p);
            left--;
            if (h == hs_page[p].hash || atomic_load_explicit(&hs_flushed[w], memory_order_acquire) >> b & 1) continue;
            hs_fail(&hs_page[p], h);
            hc_ok[w] &= ~(1ull << b);
            hs_stat_bad++;
        }
    }
}

// The pages of need (a word of them) that may join the copy now
static uint64_t hc_soft_join(size_t w, uint64_t need, int *hashes) {
    uint64_t in = 0;
    for (; need && *hashes > 0; need &= need - 1) {
        int b = __builtin_ctzll(need);
        uint64_t p = (uint64_t)w * 64 + (uint64_t)b;
        struct HsPage *g = &hs_page[p];
        if (!atomic_load_explicit(&hs_pool[p], memory_order_relaxed) || (!g->known && g->due && (int32_t)(g->due - hs_now) > 0)) continue;
        uint32_t h = hs_hash(p);
        --*hashes;
        if (g->known || (g->due && h == g->hash)) {
            g->hash = h, g->known = 1;
            in |= 1ull << b;
            hs_stat_joined++;
            if (atomic_load_explicit(&hs_pool[p], memory_order_relaxed) == 2 && !g->young) {
                if (!hs_young) hs_young = malloc(HC_SOFT_YOUNG_MAX * sizeof *hs_young);
                if (hs_young && hs_nyoung < HC_SOFT_YOUNG_MAX) {
                    hs_young[hs_nyoung].page = (uint32_t)p, hs_young[hs_nyoung++].until = hs_now + HC_SOFT_YOUNG;
                    g->young = 1;
                }
            }
        } else if (g->due) hs_fail(g, h);
        else g->hash = h, g->due = hs_now + HC_SOFT_WAIT;
    }
    return in;
}

static uint64_t hc_base(int c) { return (uint64_t)c << hc_shift; }
static uint64_t hc_chunk_size(int c) { uint64_t b = hc_base(c); return hc_nch == 1 ? hc_size : (hc_size - b < (1ull << hc_shift) ? hc_size - b : 1ull << hc_shift); }
static bool hc_live(int c) { return atomic_load_explicit(&hc_ch[c].state, memory_order_relaxed) == HC_LIVE; }

// (device.c's [perf] line) the copy in chunks: the chunks held in video memory now, all the heap spans, and those let go
// so far for room (all 0 when the copy is one buffer or off)
void vk_heap_copy_chunks(int *held, int *all, int *dropped) {
    int n = 0, nch = hc_state == 2 ? hc_nch : 0;
    for (int c = 0; c < nch; c++) n += hc_live(c);
    *held = n, *all = nch, *dropped = (int)hc_dropped_total;
}

// Whether any page of [lo, hi) holds geometry the copy mirrors: its write-watch flags are the copy's to reset, not a
// texture's (textures.c)
bool vk_heap_geometry_any(uint64_t lo, uint64_t hi) {
    if (g_vk.heap_mirror && gmem_sparse && hi > HEAP_BASE && lo < HEAP_BASE + gmem_size)  // (or a piece kept in video memory)
        for (uint64_t o = lo > HEAP_BASE ? lo - HEAP_BASE : 0; o < hi - HEAP_BASE && o < gmem_size; o = (o | (GMEM_SPARSE_CHUNK_SIZE - 1)) + 1)
            if (gmem_chunk[o / GMEM_SPARSE_CHUNK_SIZE].here) return true;
    if (hc_state <= 0 || !hc_geo || hi <= HEAP_BASE || lo >= hi) return false;
    uint64_t p0 = lo > HEAP_BASE ? (lo - HEAP_BASE) / HC_PAGE : 0, p1 = (hi - HEAP_BASE + HC_PAGE - 1) / HC_PAGE;
    if (p1 > (uint64_t)hc_words * 64) p1 = (uint64_t)hc_words * 64;
    for (uint64_t p = p0; p < p1;) {
        uint64_t w = p >> 6, take = 64 - (p & 63);
        if (take > p1 - p) take = p1 - p;
        uint64_t m = (take == 64 ? ~0ull : (1ull << take) - 1) << (p & 63);
        if (hc_geo[w] & m) return true;
        p += take;
    }
    return false;
}

// What the plan lets video memory in use come to (chunks), and what is in use now
static uint64_t hc_limit(uint64_t *usage) {
    uint64_t budget;
    vram_device_local(usage, &budget, NULL);
    uint64_t plan = (budget < hc_vram / 10 * 9 ? budget : hc_vram / 10 * 9), reserve = (uint64_t)HC_RESERVE_MB << 20;
    uint64_t lim = plan > reserve ? plan - reserve : 0, block = vram_block_size();
    uint64_t trim = (uint64_t)((double)budget * VRAM_TRIM_TARGET), at_trim = trim > block ? trim - block : 0;
    if (at_trim > plan) at_trim = plan;
    return lim > at_trim ? lim : at_trim;  // (see HC_CHUNK_SMALL_MB)
}

static bool hc_on(void) {
    if (hc_state >= 0) return hc_state;
    const char *e = getenv("SAVAGEWIND_VK_HEAP_COPY");
    int force = e ? atoi(e) : -1;
    uint64_t probe;
    bool ww = hc_soft_on() || plat_written_pages(HEAP_BASE, HC_PAGE, &probe, 2) >= 0;
    vk_tex_range_written(HEAP_BASE, HC_PAGE);  // (a texture there lost its flag to the probe)
    uint64_t vram;
    vram_device_local(NULL, NULL, &vram);
    const char *bm = getenv("SAVAGEWIND_VK_HEAP_COPY_BUDGET_MB");
    hc_vram = bm && atoll(bm) > 0 ? (uint64_t)atoll(bm) << 20 : vram;
    bool discrete = g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    uint64_t heap = kernel_heap_size();
    // (gmem_mapped, RADV's heap: no write watch on that mapping, but the game's flushes tell the same there, #1327)
    hc_state = force == 0 || (gmem_mapped && !hc_soft_on()) || !ww ? 0 : force == 1 ? 1 : force == 2 ? 2 : !discrete && !gmem_none ? 0 : 2;
    const char *cm = getenv("SAVAGEWIND_VK_HEAP_COPY_CHUNK_MB");
    unsigned def = hc_vram <= VRAM_SMALL_HEAP || gmem_none ? HC_CHUNK_SMALL_MB : HC_CHUNK_MB;
    unsigned mb = cm ? (unsigned)atoi(cm) : def;
    if (mb < 4 || mb > 1024 || (mb & (mb - 1))) mb = def;
    hc_shift = 20 + (unsigned)__builtin_ctz(mb);
    uint64_t usage, lim = hc_limit(&usage);
    LOG("[vk] heap copy in video memory: %s (%s GPU, %llu MB of video memory%s, heap %llu MB, write watch %s)\n",
        hc_state == 1 ? "on, one buffer" : hc_state == 2 ? "on, in chunks" : "off", discrete ? "discrete" : "not a discrete",
        (unsigned long long)(hc_vram >> 20), bm ? " (SAVAGEWIND_VK_HEAP_COPY_BUDGET_MB)" : "", (unsigned long long)(heap >> 20),
        hc_soft_on() ? "no, kept by the game's flushes" : ww ? "yes" : "no");
    if (hc_state == 2)
        LOG("[vk] heap copy: chunks of %u MB while video memory in use stays within %llu MB (%llu MB in use now, budget %s)\n",
            mb, (unsigned long long)(lim >> 20), (unsigned long long)(usage >> 20),
            vram_budget_ext() ? "VK_EXT_memory_budget" : "VMA's estimate");
    return hc_state;
}

// (thread) makes the chunks asked for (HC_MAKING): a buffer of video memory each, outside the lock
static void *hc_maker(void *arg) {
    (void)arg;
    pthread_mutex_lock(&hc_make_lock);
    for (;;) {
        while (!hc_make_req) pthread_cond_wait(&hc_make_cond, &hc_make_lock);
        hc_make_req = false;
        for (int c = 0; c < hc_nch; c++) {
            if (atomic_load(&hc_ch[c].state) != HC_MAKING) continue;
            uint64_t gen = hc_gen;
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hc_chunk_size(c),
                                     .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT,
                                          .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
            VkBuffer b;
            VmaAllocation m;
            pthread_mutex_unlock(&hc_make_lock);
            bool ok = vmaCreateBuffer(g_vk.vma, &bi, &ai, &b, &m, NULL) == VK_SUCCESS;
            pthread_mutex_lock(&hc_make_lock);
            if (gen != hc_gen) {  // (hc_free meanwhile: for a copy gone)
                if (ok) vmaDestroyBuffer(g_vk.vma, b, m);
                break;
            }
            if (ok) hc_ch[c].buf = b, hc_ch[c].mem = m;
            atomic_store(&hc_ch[c].state, ok ? HC_MADE : HC_OVER);
        }
    }
    return NULL;
}

static void hc_chunk_destroy(int c) {
    vmaDestroyBuffer(g_vk.vma, hc_ch[c].buf, hc_ch[c].mem);
    hc_ch[c].buf = VK_NULL_HANDLE;
    hc_ch[c].mem = NULL;
}

void hc_free(void) {
    pthread_mutex_lock(&hc_make_lock);  // (hc_maker between chunks)
    bool any = false;
    for (int c = 0; c < hc_nch; c++) any |= hc_ch[c].buf != VK_NULL_HANDLE;
    if (any) {
        vk_wait_seq(submit_seq);
        vk_dyn_forget();  // (a new buffer may get the old handle: nothing recorded may be taken as still bound)
        setc_gen++;
        for (int c = 0; c < hc_nch; c++)
            if (hc_ch[c].buf) hc_chunk_destroy(c);
    }
    memset(hc_ch, 0, sizeof hc_ch);
    hc_nch = 0;
    hc_gen++;
    pthread_mutex_unlock(&hc_make_lock);
    hc_size = 0;
    free(hc_geo), free(hc_ok), free(hc_pages);
    hc_geo = hc_ok = hc_pages = NULL;
    hc_nspans = 0;
    hc_want_any = hc_dying_any = false;
}

static bool hc_ready(void) {  // the copy, made for the heap as imported now
    if ((!gmem_buf && !gmem_none) || g_vk.heap_mirror || !hc_on()) return false;
    uint64_t size = gmem_none ? gmem_want() : gmem_size;
    if (hc_size == size) return hc_nch > 0;
    hc_free();
    hc_size = size;
    while (hc_state == 2 && (hc_size + (1ull << hc_shift) - 1) >> hc_shift > HC_MAXCH) hc_shift++;
    if (hc_state == 1) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT,
                                      .requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &hc_ch[0].buf, &hc_ch[0].mem, NULL) != VK_SUCCESS) {
            LOG("[vk] heap copy: no room for %llu MB in video memory, in chunks\n", (unsigned long long)(size >> 20));
            hc_ch[0].buf = VK_NULL_HANDLE;
            hc_state = 2;
            hc_size = 0;
            return hc_ready();
        }
        hc_shift = 63;
        hc_nch = 1;
        atomic_store(&hc_ch[0].state, HC_LIVE);
        LOG("[vk] heap copy: %llu MB in video memory\n", (unsigned long long)(size >> 20));
    } else {
        pthread_mutex_lock(&hc_make_lock);
        hc_nch = (int)((hc_size + (1ull << hc_shift) - 1) >> hc_shift);
        pthread_mutex_unlock(&hc_make_lock);
        if (!hc_maker_up) {
            pthread_t t;
            hc_maker_up = pthread_create(&t, NULL, hc_maker, NULL) == 0;
            if (hc_maker_up) pthread_detach(t);
            else { hc_nch = 0; hc_state = 0; return false; }
        }
        hc_lists = 0;
    }
    hc_words = (size_t)((size / HC_PAGE + 63) / 64);
    hc_geo = calloc(hc_words, 8), hc_ok = calloc(hc_words, 8);
    hc_pages_max = 65536;
    hc_pages = malloc(hc_pages_max * sizeof *hc_pages);
    return true;
}

// [lo, hi) of the heap (offsets) no longer as the copy holds it
static void hc_stale(uint64_t lo, uint64_t hi) {
    if (!hc_ok) return;
    if (hi > hc_size) hi = hc_size;
    for (uint64_t p = lo / HC_PAGE; p < (hi + HC_PAGE - 1) / HC_PAGE; p++) hc_ok[p >> 6] &= ~(1ull << (p & 63));
}

// The CPU wrote guest memory during a list (the write watch tells the next list)
void hc_cpu_wrote(uint64_t addr, uint64_t size) {
    if (hc_ok && addr >= HEAP_BASE && addr < HEAP_BASE + hc_size) hc_stale(addr - HEAP_BASE, addr - HEAP_BASE + size);
}

// (chunks: a word of hc_geo / hc_ok, 64 pages, lies in one chunk)
static int hc_word_chunk(size_t w) { return (int)(((uint64_t)w * 64 * HC_PAGE) >> hc_shift); }

// The spans the queries cover: runs of geometry words (64 pages, 256 KB) of live chunks joined across gaps, with the
// smallest gap that leaves at most hc_spans_cap of them
static void hc_spans_make(void) {
    static bool env;
    if (!env) {
        env = true;
        const char *e = getenv("SAVAGEWIND_VK_HEAP_COPY_SPANS");
        if (e && atoi(e) > 0) hc_spans_cap = atoi(e) < HC_SPANS_MAX ? atoi(e) : HC_SPANS_MAX;
    }
    for (size_t gap = 1;; gap *= 2) {
        int n = 0;
        size_t w = 0;
        bool over = false;
        while (w < hc_words) {
            while (w < hc_words && !(hc_geo[w] && hc_live(hc_word_chunk(w)))) w++;
            if (w == hc_words) break;
            size_t lo = w, last = w;
            for (; w < hc_words && w - last <= gap; w++)
                if (hc_geo[w] && hc_live(hc_word_chunk(w))) last = w;
            if (n == hc_spans_cap) { over = true; break; }
            hc_span[n].lo = (uint64_t)lo * 64 * HC_PAGE;
            hc_span[n].hi = (uint64_t)(last + 1) * 64 * HC_PAGE;
            if (hc_span[n].hi > hc_size) hc_span[n].hi = hc_size;
            n++;
            w = last + 1;
        }
        if (!over) { hc_nspans = n; break; }
    }
    hc_geo_new = false;
}

// A live chunk goes: out of the copy now, its buffer destroyed once the GPU is past what was recorded with it
static void hc_chunk_drop(int c) {
    atomic_store(&hc_ch[c].state, HC_DYING);
    hc_ch[c].dead_seq = vk_pending_seq();
    hc_stale(hc_base(c), hc_base(c) + hc_chunk_size(c));
    hc_dying_any = true;
    hc_geo_new = true;  // (spans without it)
    hc_dropped_total++;
}

// (chunks, as a list begins) made chunks go live, dead ones are destroyed, wanted ones are asked for within the plan,
// and every HC_LOOK lists the plan is looked at again
static void hc_chunks_step(void) {
    int live = 0, making = 0;
    bool req = false;
    uint64_t done = hc_dying_any ? vk_completed_seq() : 0;
    bool dying = false;
    for (int c = 0; c < hc_nch; c++) {
        int s = atomic_load(&hc_ch[c].state);
        if (s == HC_MADE) {  // (its pages aren't in hc_ok: this list copies them)
            atomic_store(&hc_ch[c].state, s = HC_LIVE);
            hc_geo_new = true;
            hc_made_total++;
        } else if (s == HC_DYING) {
            if (done >= hc_ch[c].dead_seq) {
                vk_dyn_forget();  // (as hc_free)
                setc_gen++;
                hc_chunk_destroy(c);
                atomic_store(&hc_ch[c].state, s = HC_NONE);
            } else dying = true;
        }
        live += s == HC_LIVE;
        making += s == HC_MAKING;
    }
    hc_dying_any = dying;
    uint64_t chunk = 1ull << hc_shift;
    bool look = ++hc_lists % HC_LOOK == 0;
    if (hc_want_any || look) {
        uint64_t usage, lim = hc_limit(&usage);
        usage += (uint64_t)making * chunk;
        if (look) {
            int worst = -1, best = -1;  // (the least fetched live chunk, the most missed one not made)
            for (int c = 0; c < hc_nch; c++) {
                int s = atomic_load(&hc_ch[c].state);
                if (s == HC_LIVE && (worst < 0 || hc_ch[c].fetches < hc_ch[worst].fetches)) worst = c;
                if ((s == HC_OVER || s == HC_WANT) && (best < 0 || hc_ch[c].missed > hc_ch[best].missed)) best = c;
            }
            if (worst >= 0 && usage > lim) hc_chunk_drop(worst), live--;  // (over the plan: one a look)
            else if (worst >= 0 && best >= 0 && hc_ch[best].missed > 64 && hc_ch[best].missed > 4 * hc_ch[worst].fetches + 64 &&
                     usage + chunk > lim)
                hc_chunk_drop(worst), live--;  // (the room for a busier one, made from a later look)
            for (int c = 0; c < hc_nch; c++) {
                if (atomic_load(&hc_ch[c].state) == HC_OVER) atomic_store(&hc_ch[c].state, hc_ch[c].missed ? HC_WANT : HC_NONE);
                hc_ch[c].fetches = hc_ch[c].missed = 0;
            }
            hc_want_any = true;
        }
        if (hc_want_any) {
            hc_want_any = false;
            for (;;) {  // (the most missed first)
                int best = -1;
                for (int c = 0; c < hc_nch; c++)
                    if (atomic_load(&hc_ch[c].state) == HC_WANT && (best < 0 || hc_ch[c].missed > hc_ch[best].missed)) best = c;
                if (best < 0) break;
                if (usage + chunk > lim || hc_dying_any) { atomic_store(&hc_ch[best].state, HC_OVER); continue; }
                atomic_store(&hc_ch[best].state, HC_MAKING);
                usage += chunk;
                req = true;
            }
        }
    }
    if (req) {
        pthread_mutex_lock(&hc_make_lock);
        hc_make_req = true;
        pthread_cond_signal(&hc_make_cond);
        pthread_mutex_unlock(&hc_make_lock);
    }
}

static void hc_copy_flush(VkCommandBuffer *cb, VkBuffer dst, VkBufferCopy *rg, int *nrg) {
    if (!*nrg) return;
    if (!*cb) {
        *cb = vk_upload_cmd();
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,  // (earlier lists' fetches of these pages)
                               .srcStageMask = VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT};
        rec_CmdPipelineBarrier2(*cb, &(VkDependencyInfo){.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                                         .pMemoryBarriers = &mb});
    }
    VkBuffer src = gmem_buf;
    if (gmem_none) {  // (no import to copy from: through the upload ring)
        uint64_t n = 0;
        for (int i = 0; i < *nrg; i++) n += rg[i].size;
        VkSpan sp = vk_transient(n, 16);
        src = sp.buf;
        for (int i = 0; i < *nrg; sp.off += rg[i].size, sp.ptr = (uint8_t *)sp.ptr + rg[i].size, i++) {
            memcpy(sp.ptr, (const void *)(uintptr_t)(HEAP_BASE + rg[i].srcOffset), rg[i].size);
            rg[i].srcOffset = sp.off;
        }
    }
    int lo = *nrg;  // (two imports: the runs from the first, then those from the second, whose offsets start at the split)
    if (gmem_buf_hi) for (lo = 0; lo < *nrg && rg[lo].srcOffset < maxwell_gmem_split_at; lo++) {}
    for (int i = lo; i < *nrg; i++) rg[i].srcOffset -= maxwell_gmem_split_at;
    if (lo) rec_CmdCopyBuffer(*cb, src, dst, (uint32_t)lo, rg);
    if (lo < *nrg) rec_CmdCopyBuffer(*cb, gmem_buf_hi, dst, (uint32_t)(*nrg - lo), rg + lo);
    for (int i = 0; i < *nrg; i++) hc_stat_bytes += rg[i].size;
    hc_stat_runs += (uint64_t)*nrg;
    *nrg = 0;
}

// A list begins: the written geometry pages leave the copy, and every geometry page of a live chunk it doesn't hold
// is copied over (runs of pages, in the list's upload commands: before its draws)
void hc_list_begin(void) {
    if (!hc_ready()) return;
    uint64_t t0 = SDL_GetTicksNS();
    uint64_t b0 = hc_stat_bytes, r0 = hc_stat_runs, w0 = hc_stat_written;  // (the slow-list line below)
    if (hc_state == 2) hc_chunks_step();
    bool remade = hc_geo_new, all = hc_all_stale;
    int full = 0;
    if (hc_geo_new) hc_spans_make();
    int hashes = HC_SOFT_HASHES;
    if (hc_soft) hc_soft_begin();
    if (hc_all_stale) memset(hc_ok, 0, hc_words * 8), hc_all_stale = false;
    static int peek = -1;
    if (peek < 0) peek = !getenv("SAVAGEWIND_VK_HEAP_COPY_PEEK") || atoi(getenv("SAVAGEWIND_VK_HEAP_COPY_PEEK"));
    for (int i = 0; i < hc_nspans && !hc_soft; i++) {
        // (a write after the look is in the next list's query, as one after the query is)
        if (peek && plat_any_written(HEAP_BASE + hc_span[i].lo, hc_span[i].hi - hc_span[i].lo) == 0) continue;
        hc_stat_resets++;
        long n = plat_written_pages(HEAP_BASE + hc_span[i].lo, hc_span[i].hi - hc_span[i].lo, hc_pages, hc_pages_max);
        // (the flags it reset are textures' too: they read them from vk_tex_pages_written, textures.c)
        if (n < 0) { hc_stale(hc_span[i].lo, hc_span[i].hi); full++; vk_tex_range_written(HEAP_BASE + hc_span[i].lo, hc_span[i].hi - hc_span[i].lo); continue; }
        hc_stat_written += (uint64_t)n;
        vk_tex_pages_written(hc_pages, n);
        for (long k = 0; k < n; k++) {
            uint64_t p = (hc_pages[k] - HEAP_BASE) / HC_PAGE;
            hc_ok[p >> 6] &= ~(1ull << (p & 63));
        }
    }
    uint64_t tq = SDL_GetTicksNS() - t0;
    hc_stat_query_ns += tq;
    perfcount_add(PC_HEAP_LOOK_NS, tq);
    VkBufferCopy rg[256];
    int nrg = 0, rc = -1;  // (rc: the chunk rg's runs go to)
    VkCommandBuffer cb = VK_NULL_HANDLE;
    for (size_t w = 0; w < hc_words; w++) {
        uint64_t need = hc_geo[w] & ~hc_ok[w];
        if (!need) continue;
        int c = hc_nch == 1 ? 0 : hc_word_chunk(w);
        if (!hc_live(c)) continue;  // (not held: fetched in place)
        if (hc_soft && !(need = hc_soft_join(w, need, &hashes))) continue;
        if (c != rc) hc_copy_flush(&cb, rc >= 0 ? hc_ch[rc].buf : VK_NULL_HANDLE, rg, &nrg), rc = c;
        uint64_t base = hc_base(c);
        hc_ok[w] |= need;
        for (; need; need &= need - 1) {
            uint64_t off = ((uint64_t)w * 64 + (uint64_t)__builtin_ctzll(need)) * HC_PAGE;
            if (nrg && rg[nrg - 1].srcOffset + rg[nrg - 1].size == off && !(gmem_buf_hi && off == maxwell_gmem_split_at)) { rg[nrg - 1].size += HC_PAGE; continue; }
            if (nrg == 256) hc_copy_flush(&cb, hc_ch[c].buf, rg, &nrg);
            rg[nrg++] = (VkBufferCopy){off, off - base, HC_PAGE};
        }
    }
    if (rc >= 0) hc_copy_flush(&cb, hc_ch[rc].buf, rg, &nrg);
    if (cb) {
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT,
                               .dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT};
        rec_CmdPipelineBarrier2(cb, &(VkDependencyInfo){.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                                        .pMemoryBarriers = &mb});
    }
    uint64_t tt = SDL_GetTicksNS() - t0;
    if (tt > 5000000) {  // a list the copy held up: what it did
        uint64_t spanned = 0;
        for (int i = 0; i < hc_nspans; i++) spanned += hc_span[i].hi - hc_span[i].lo;
        LOG("[vk] heap copy, slow list: %.1f ms (query %.1f ms over %d spans, %.0f MB; %llu pages written, %d spans over the "
            "page list), %.1f MB copied in %llu runs%s%s\n", tt / 1e6, tq / 1e6, hc_nspans, spanned / 1048576.0,
            (unsigned long long)(hc_stat_written - w0), full, (hc_stat_bytes - b0) / 1048576.0,
            (unsigned long long)(hc_stat_runs - r0), remade ? ", spans remade" : "", all ? ", all stale" : "");
    }
    static int every = -1;
    if (every < 0) every = getenv("SAVAGEWIND_VK_HEAP_COPY_LOG") ? atoi(getenv("SAVAGEWIND_VK_HEAP_COPY_LOG")) : 0;
    if (every > 0 && ++hc_stat_lists >= (uint64_t)every) {
        size_t geo = 0, geo_held = 0;
        for (size_t w = 0; w < hc_words; w++) {
            geo += (size_t)__builtin_popcountll(hc_geo[w]);
            if (hc_live(hc_nch == 1 ? 0 : hc_word_chunk(w))) geo_held += (size_t)__builtin_popcountll(hc_geo[w]);
        }
        double f = (double)hc_stat_lists;
        uint64_t spanned = 0;
        for (int i = 0; i < hc_nspans; i++) spanned += hc_span[i].hi - hc_span[i].lo;
        LOG("[vk] heap copy, a list: %.1f KB copied in %.1f runs, %.0f pages written, query %.3f ms over %d spans (%.0f MB, %.1f reset); "
            "fetches %.0f from the copy, %.0f in place (%.0f across a chunk's edge, %.0f in chunks not held); geometry %.1f MB "
            "(%.1f MB in held chunks)\n", hc_stat_bytes / f / 1024, hc_stat_runs / f, hc_stat_written / f,
            hc_stat_query_ns / f / 1e6, hc_nspans, spanned / 1048576.0, hc_stat_resets / f, hc_stat_mirror / f, hc_stat_inplace / f, hc_stat_edge / f,
            hc_stat_nochunk / f, geo * HC_PAGE / 1048576.0, geo_held * HC_PAGE / 1048576.0);
        if (hc_state == 2) {
            int n[HC_OVER + 1] = {0};
            for (int c = 0; c < hc_nch; c++) n[atomic_load(&hc_ch[c].state)]++;
            uint64_t usage, lim = hc_limit(&usage);
            LOG("[vk] heap copy, chunks of %u MB: %d live (%d made, %d dropped so far), %d being made, %d over the plan, "
                "%d going; video memory in use %llu MB of %llu MB\n", 1u << (hc_shift - 20), n[HC_LIVE],
                (int)hc_made_total, (int)hc_dropped_total, n[HC_MAKING] + n[HC_MADE], n[HC_OVER] + n[HC_WANT], n[HC_DYING],
                (unsigned long long)(usage >> 20), (unsigned long long)(lim >> 20));
        }
        hc_stat_lists = hc_stat_bytes = hc_stat_runs = hc_stat_inplace = hc_stat_mirror = hc_stat_query_ns = hc_stat_written = 0;
        hc_stat_edge = hc_stat_nochunk = hc_stat_resets = 0;
        if (hc_soft) LOG("[vk] heap copy kept by flushes: %llu pages joined, %llu changed with no flush so far\n", (unsigned long long)hs_stat_joined,
                         (unsigned long long)hs_stat_bad);
    }
}

// (GPU overlap) Vertex and index data the CPU rewrites every frame, copied at translation (#620, #629, #683, #717).
// The overlap tells the game a frame is done one frame early (renderer_wait_seq), and BOTW writes some of its vertex
// data into a ring it reuses after that wait: rain and torch particles, read in place, came out stretched across the
// screen for a frame where the GPU was a frame behind (RTX 5060 at 160 fps, the Deck with frame generation). Copying
// every small fetch cost 151 -> 136 fps in heavy rain (RTX 3060, 1080p); turning the overlap off, 150 -> 95. The data
// that raced, in the Lanayru rain, was 129 B - 2 KB fetches all within 2 MB of the heap; the rest of the in-place
// fetches the CPU writes did not change while read. So the regions are learned: some small fetches are hashed when
// recorded and again right after the real wait on their submission; a change (the CPU wrote it while the GPU could
// still read it) marks its region, and from then on every fetch in a marked region is copied. Never GPU data (gw).
// The samples go to the waiting thread through a ring the render thread never waits on (one in 4 under a lock cost
// 4% of the frame rate). In the rain the ring was learned in its first second, and nothing the CPU wrote changed while
// read after that; 150.9 -> 149.5 fps (4 runs each, interleaved).
// A region is marked only once it changed while read in VDYN_HITS different frames, each within a second of the last,
// and not on a loading screen: a fast travel reuses freed memory for new meshes once, and its load marked ~30 regions in
// one go; every fetch in them then went through the copy for the rest of the session (upload 200 -> 1200 MB per 2 s,
// 60 -> 54 fps on a GTX 1070, #815). The ring that races is rewritten every frame, and is still marked in a few frames.
// In a marked region only fetches up to VDYN_COPY_MAX are copied (the ring's are 129 B - 2 KB), not the meshes around it.
// Vertex data GPU-written too (gw: storing shaders write it as well) is learned and copied the same way: BOTW's rain
// particles are such a ring, both the CPU and its shaders write it. It was left out (read in place: a copy made at
// translation misses what a shader writes before the draw), and on a GPU a frame behind the CPU the rain came out as
// streaks across the screen (#956: an RTX 2060 at 120 fps; its 6 GB heap copy in chunks). Only a region seen changed
// while read in VDYN_HITS frames is copied, as for the rest (the rain's ring: one region); every small GPU-written fetch
// is sampled, not one in 32, so that ring is learned in the rain's first frames.
// A region seen changed while read once is suspect for VDYN_WINDOW frames: every small fetch in it is sampled, not one in
// 32, and its VDYN_HITS changes may come anywhere in that window. A hit effect's ring (a sword striking an enemy, #1346)
// is drawn for 2 - 3 frames only; one fetch in 32, needing three changes each within a second of the last, never marked
// it, and with DLSS (the GPU a frame behind) each hit's effect came out stretched across the sky for a frame. A mesh
// region a streaming pass reuses once changes in one frame, so it is still not marked (#815).
// The samples are checked at every frame fence, not only after a real wait: with a frame rate cap the GPU has finished
// by then, so nothing was checked (27 times in 7000 frames at 72 fps), the ring of samples filled up and no region was
// learned. The particles of every effect share a ring of ~320 KB; a new effect moves the others' data in it, and Death
// Mountain's cloud came out stretched for a frame at each hit (#1346). The regions beside a marked one are suspect for
// good: the ring can cross into them.
// SAVAGEWIND_VK_VDYN=0: off; =2: every fetch up to 4 KB copied (no learning, the cost above).
#define VDYN_N 4096
#define VDYN_SAMPLE_MAX 4096
#define VDYN_SHIFT 20  // (a region: 1 MB; 64 KB ones took 10 marks to cover the ring instead of 2)
#define VDYN_SMASK 31  // (one small fetch in 32 sampled)
#define VDYN_HITS 3
#define VDYN_WINDOW 600  // (frames a changed region stays suspect: ~10 s at 60 fps)
#define VDYN_COPY_MAX (64u << 10)
static int vdyn_mode = -1;
static _Atomic uint8_t vdyn[HEAP_MAX_LARGEST >> VDYN_SHIFT];  // (a region: 1 once marked, see above)
static uint8_t vdyn_hits[HEAP_MAX_LARGEST >> VDYN_SHIFT];       // (vdyn_lock: frames it changed in, in a row)
static uint64_t vdyn_last[HEAP_MAX_LARGEST >> VDYN_SHIFT];      // (vdyn_lock: the frame of the last change)
static _Atomic uint64_t vdyn_suspect[HEAP_MAX_LARGEST >> VDYN_SHIFT];  // (sampled in full until this frame, see above)
static struct { uint64_t addr, size, hash, seq; } vdyn_chk[VDYN_N];
static _Atomic uint64_t vdyn_w, vdyn_r;  // (written by the render thread / read by a waiting thread)
static uint64_t vdyn_tick;
static _Atomic int vdyn_marked;
static pthread_mutex_t vdyn_lock = PTHREAD_MUTEX_INITIALIZER;  // (the readers)

static int vdyn_on(void) {
    if (vdyn_mode < 0) {
        const char *e = getenv("SAVAGEWIND_VK_VDYN");
        vdyn_mode = !gpu_overlap() ? 0 : e ? atoi(e) : 1;
        LOG("[vk] vertex data the CPU rewrites while it is read: %s\n",
            vdyn_mode == 2 ? "every fetch up to 4 KB copied" : vdyn_mode ? "its regions learned and copied" : "read in place");
    }
    return vdyn_mode;
}

static bool vdyn_hit(uint64_t addr, uint64_t size) {
    if (!atomic_load_explicit(&vdyn_marked, memory_order_relaxed) || addr < HEAP_BASE || addr + size > HEAP_BASE + HEAP_MAX) return false;
    for (uint64_t r = (addr - HEAP_BASE) >> VDYN_SHIFT, e = (addr + size - 1 - HEAP_BASE) >> VDYN_SHIFT; r <= e; r++)
        if (atomic_load_explicit(&vdyn[r], memory_order_relaxed)) return true;
    return false;
}

// (render thread) a fetch read in place: copied instead (false) if its region was marked; some small ones sampled
static bool vdyn_fetch(uint64_t addr, uint64_t size, bool gw) {
    if (!size || g_vk.heap_mirror || !vdyn_on()) return true;  // (heap_mirror: the GPU reads a copy as of the submission)
    if (gw && !OPT_ON(VDYN_GW)) return true;  // (opt vdyn_gw 0: vertex data shaders write is read in place, as before Beta 1)
    if (vdyn_mode == 2 && size <= VDYN_SAMPLE_MAX && !gw) return false;
    if (size <= VDYN_COPY_MAX && vdyn_hit(addr, size))
        return gw && gw_pending_covers(addr, addr + size);  // (written in full by a shader ahead of it: in place)
    if (size > VDYN_SAMPLE_MAX || addr < HEAP_BASE || addr + size > HEAP_BASE + HEAP_MAX) return true;
    if (!gw && (++vdyn_tick & VDYN_SMASK) &&
        atomic_load_explicit(&vdyn_suspect[(addr - HEAP_BASE) >> VDYN_SHIFT], memory_order_relaxed) <= renderer_present_count())
        return true;
    uint64_t w = atomic_load_explicit(&vdyn_w, memory_order_relaxed);
    if (w - atomic_load_explicit(&vdyn_r, memory_order_acquire) >= VDYN_N) return true;  // (full: no sample)
    __typeof__(vdyn_chk[0]) *c = &vdyn_chk[w % VDYN_N];
    c->addr = addr, c->size = size, c->seq = vk_pending_seq();
    c->hash = hash_words(0x9E3779B97F4A7C15ull, (const void *)(uintptr_t)addr, size & ~3ull);
    atomic_store_explicit(&vdyn_w, w + 1, memory_order_release);
    return true;
}

extern bool framepace_loading_ui(void);
// (renderer_wait_seq, right after a real wait on submission seq) the samples recorded up to it, hashed again
void vdyn_check(uint64_t seq) {
    if (vdyn_mode != 1 || pthread_mutex_trylock(&vdyn_lock)) return;
    uint64_t r = atomic_load_explicit(&vdyn_r, memory_order_relaxed), w = atomic_load_explicit(&vdyn_w, memory_order_acquire);
    for (; r < w && vdyn_chk[r % VDYN_N].seq <= seq; r++) {
        __typeof__(vdyn_chk[0]) *c = &vdyn_chk[r % VDYN_N];
        if (hash_words(0x9E3779B97F4A7C15ull, (const void *)(uintptr_t)c->addr, c->size & ~3ull) == c->hash) continue;
        uint64_t reg = (c->addr - HEAP_BASE) >> VDYN_SHIFT, frame = renderer_present_count();
        if (framepace_loading_ui() || frame == vdyn_last[reg]) continue;
        vdyn_hits[reg] = frame - vdyn_last[reg] <= VDYN_WINDOW && vdyn_hits[reg] < 255 ? vdyn_hits[reg] + 1 : 1;
        vdyn_last[reg] = frame;
        if (atomic_load_explicit(&vdyn_suspect[reg], memory_order_relaxed) != UINT64_MAX)
            atomic_store_explicit(&vdyn_suspect[reg], frame + VDYN_WINDOW, memory_order_relaxed);
        if (vdyn_hits[reg] < VDYN_HITS) continue;
        if (atomic_exchange_explicit(&vdyn[reg], 1, memory_order_relaxed)) continue;
        if (reg) atomic_store_explicit(&vdyn_suspect[reg - 1], UINT64_MAX, memory_order_relaxed);
        if (reg + 1 < sizeof vdyn) atomic_store_explicit(&vdyn_suspect[reg + 1], UINT64_MAX, memory_order_relaxed);
        int n = atomic_fetch_add_explicit(&vdyn_marked, 1, memory_order_relaxed);
        if (n < 32) LOG("[vk] vertex data rewritten while read at %llx (%llu bytes): the %u KB around it copied from now on\n",
                        (unsigned long long)c->addr, (unsigned long long)c->size, 1u << (VDYN_SHIFT - 10));
    }
    atomic_store_explicit(&vdyn_r, r, memory_order_release);
    pthread_mutex_unlock(&vdyn_lock);
}

// (testing) SAVAGEWIND_VK_RACE_PROBE=1: what the GPU reads of guest memory in place (or through the heap copy, which
// the GPU fills when it gets to the list) changing between translation and the real wait on its submission, by kind
// and size, whatever vdyn does: one fetch in 8 of every size up to 256 KB hashed when recorded and again after the
// wait. A "[race]" line every 600 checks: samples, changes, and the biggest changed fetches.
enum { RP_VTX_S, RP_VTX_L, RP_IDX_S, RP_IDX_L, RP_GW_VTX, RP_GW_IDX, RP_KINDS };
static const char *const rp_kind_name[RP_KINDS] = {"vertex<=4K", "vertex>4K", "index<=4K", "index>4K", "gpu-written vertex",
                                                   "gpu-written index"};
#define RP_N 16384
#define RP_MAX (256u << 10)
static int rp_on = -1;
static struct { uint64_t addr, size, hash, seq; int kind; } rp_chk[RP_N];
static _Atomic uint64_t rp_sub_cpu[RP_KINDS];  // (of those: the CPU wrote the pages since translation - write watch)
static _Atomic uint64_t rp_w, rp_r, rp_s;  // (written by the render thread; read after the wait / in the recorder's turn)
static uint64_t rp_tick, rp_samples[RP_KINDS], rp_changed[RP_KINDS], rp_checks;
static _Atomic uint64_t rp_sub_samples[RP_KINDS], rp_sub_changed[RP_KINDS];  // (changed before the GPU had the submission)
static uint64_t rp_big_addr, rp_big_size;
static pthread_mutex_t rp_lock = PTHREAD_MUTEX_INITIALIZER;
void race_probe_note(uint64_t addr, uint64_t size, bool index) {
    if (rp_on < 0) {
        rp_on = getenv("SAVAGEWIND_VK_RACE_PROBE") && atoi(getenv("SAVAGEWIND_VK_RACE_PROBE"));
        if (rp_on) LOG("[race] probe on: in-place vertex / index fetches hashed at translation and after their wait\n");
    }
    if (!rp_on || !size || size > RP_MAX || addr < HEAP_BASE || addr + size > HEAP_BASE + HEAP_MAX || (++rp_tick & 7)) return;
    bool gw = gw_overlaps(addr, addr + size);  // (GPU-written: may change by the GPU's own writes too)
    uint64_t w = atomic_load_explicit(&rp_w, memory_order_relaxed), r = atomic_load_explicit(&rp_r, memory_order_acquire),
             rs = atomic_load_explicit(&rp_s, memory_order_acquire);
    if (w - (r < rs ? r : rs) >= RP_N) return;
    __typeof__(rp_chk[0]) *c = &rp_chk[w % RP_N];
    c->addr = addr, c->size = size, c->seq = vk_pending_seq();
    c->kind = gw ? (index ? RP_GW_IDX : RP_GW_VTX) : (index ? RP_IDX_S : RP_VTX_S) + (size > VDYN_SAMPLE_MAX);
    if (gw) {  // (the CPU's writes from here on, apart from the GPU's: write watch, reset now; the GPU's don't count there)
        uint64_t pages[64];
        plat_written_pages(addr & ~0xFFFull, ((addr + size + 0xFFF) & ~0xFFFull) - (addr & ~0xFFFull), pages, 64);
    }
    c->hash = hash_words(0x9E3779B97F4A7C15ull, (const void *)(uintptr_t)addr, size & ~3ull);
    atomic_store_explicit(&rp_w, w + 1, memory_order_release);
}
void race_probe_check(uint64_t seq) {
    if (rp_on <= 0 || pthread_mutex_trylock(&rp_lock)) return;
    uint64_t r = atomic_load_explicit(&rp_r, memory_order_relaxed), w = atomic_load_explicit(&rp_w, memory_order_acquire);
    for (; r < w && rp_chk[r % RP_N].seq <= seq; r++) {
        __typeof__(rp_chk[0]) *c = &rp_chk[r % RP_N];
        rp_samples[c->kind]++;
        if (hash_words(0x9E3779B97F4A7C15ull, (const void *)(uintptr_t)c->addr, c->size & ~3ull) == c->hash) continue;
        rp_changed[c->kind]++;
        if (c->size > rp_big_size) rp_big_size = c->size, rp_big_addr = c->addr;
    }
    atomic_store_explicit(&rp_r, r, memory_order_release);
    if (++rp_checks % 600 == 0) {
        char line[512];
        int n = 0;
        for (int k = 0; k < RP_KINDS; k++)
            n += snprintf(line + n, sizeof line - n, " %s %llu/%llu", rp_kind_name[k], (unsigned long long)rp_changed[k],
                          (unsigned long long)rp_samples[k]);
        LOG("[race] changed while read (of sampled):%s; biggest %llu bytes at %llx\n", line, (unsigned long long)rp_big_size,
            (unsigned long long)rp_big_addr);
        n = 0;
        for (int k = 0; k < RP_KINDS; k++)
            n += snprintf(line + n, sizeof line - n, " %s %llu/%llu (CPU %llu)", rp_kind_name[k],
                          (unsigned long long)atomic_exchange(&rp_sub_changed[k], 0), (unsigned long long)atomic_exchange(&rp_sub_samples[k], 0),
                          (unsigned long long)atomic_exchange(&rp_sub_cpu[k], 0));
        LOG("[race] changed before the GPU had the submission:%s\n", line);
        memset(rp_samples, 0, sizeof rp_samples);
        memset(rp_changed, 0, sizeof rp_changed);
        rp_big_size = rp_big_addr = 0;
    }
    pthread_mutex_unlock(&rp_lock);
}

// (recorder's turn, right before submission seq goes to the driver) the samples recorded into it, hashed again: a change
// here was made after translation and before the GPU could read it
static void race_probe_submit_run(void *arg) {
    uint64_t seq = (uint64_t)(uintptr_t)arg;
    uint64_t s = atomic_load_explicit(&rp_s, memory_order_relaxed), w = atomic_load_explicit(&rp_w, memory_order_acquire);
    for (; s < w && rp_chk[s % RP_N].seq <= seq; s++) {
        __typeof__(rp_chk[0]) *c = &rp_chk[s % RP_N];
        atomic_fetch_add_explicit(&rp_sub_samples[c->kind], 1, memory_order_relaxed);
        if (hash_words(0x9E3779B97F4A7C15ull, (const void *)(uintptr_t)c->addr, c->size & ~3ull) != c->hash) {
            atomic_fetch_add_explicit(&rp_sub_changed[c->kind], 1, memory_order_relaxed);
            if (plat_any_written(c->addr, c->size) == 1) atomic_fetch_add_explicit(&rp_sub_cpu[c->kind], 1, memory_order_relaxed);
        }
    }
    atomic_store_explicit(&rp_s, s, memory_order_release);
}
void race_probe_submit(uint64_t seq) {
    if (rp_on > 0) rec_custom(race_probe_submit_run, (void *)(uintptr_t)seq);
    else if (rp_on == 0) atomic_store_explicit(&rp_s, atomic_load_explicit(&rp_w, memory_order_relaxed), memory_order_relaxed);
}

void vdyn_reset(void) {  // (vk_exec_reset, the GPU idle: another boot, other buffers)
    pthread_mutex_lock(&vdyn_lock);
    for (size_t i = 0; i < sizeof vdyn; i++) {
        atomic_store_explicit(&vdyn[i], 0, memory_order_relaxed);
        atomic_store_explicit(&vdyn_suspect[i], 0, memory_order_relaxed);
    }
    memset(vdyn_hits, 0, sizeof vdyn_hits);
    memset(vdyn_last, 0, sizeof vdyn_last);
    atomic_store(&vdyn_marked, 0);
    atomic_store(&vdyn_r, atomic_load(&vdyn_w));
    pthread_mutex_unlock(&vdyn_lock);
}

// A vertex or index fetch: from the copy if it holds [addr, addr + size) as it is now - within one live chunk - else
// in place from the import (guest_direct), its pages then geometry for the next list's copy (and its chunk wanted).
// While a storing shader whose stores aren't known holds the list (barr.chunk_hold), in place. With no import (gmem_none)
// "in place" is false: the caller copies it.
bool guest_fetch(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    bool gw = size ? gw_overlaps(addr, addr + size) : false;
    if (gsnap_verts() && size && size <= gsnap_verts_max() && !gw) return false;  // (copied)
    if (!vdyn_fetch(addr, size, gw)) return false;  // (copied)
    bool direct = guest_direct(addr, size, buf, off);
    if (!direct && (!gmem_none || addr < HEAP_BASE)) return false;
    if (!hc_nch) return direct;
    if (barr.chunk_hold || !size || addr + size > HEAP_BASE + hc_size || gw) {
        hc_stat_inplace++;
        return direct;
    }
    uint64_t o = addr - HEAP_BASE, p0 = o / HC_PAGE, p1 = (o + size - 1) / HC_PAGE;
    bool all = true;
    if ((p0 >> 6) == (p1 >> 6)) {
        uint64_t w = p0 >> 6;
        uint64_t m = (~0ull << (p0 & 63)) & (~0ull >> (63 - (p1 & 63)));
        if ((hc_ok[w] & m) != m) all = false;
        if ((hc_geo[w] & m) != m) hc_geo[w] |= m, hc_geo_new = true;
    } else {
        for (uint64_t w = p0 >> 6; w <= p1 >> 6; w++) {
            uint64_t m = ~0ull;
            if (w == p0 >> 6) m &= ~0ull << (p0 & 63);
            if (w == p1 >> 6) m &= ~0ull >> (63 - (p1 & 63));
            if ((hc_ok[w] & m) != m) all = false;
            if ((hc_geo[w] & m) != m) hc_geo[w] |= m, hc_geo_new = true;
        }
    }
    int c = (int)(o >> hc_shift), c1 = (int)((o + size - 1) >> hc_shift);
    HcChunk *ch = &hc_ch[c];
    if (c != c1) {  // (both wanted: their other fetches)
        for (int k = c; k <= c1; k++)
            if (atomic_load_explicit(&hc_ch[k].state, memory_order_relaxed) == HC_NONE)
                atomic_store_explicit(&hc_ch[k].state, HC_WANT, memory_order_relaxed), hc_want_any = true;
        hc_stat_edge++, hc_stat_inplace++;
        return direct;
    }
    int s = atomic_load_explicit(&ch->state, memory_order_relaxed);
    if (s != HC_LIVE) {
        if (s == HC_NONE) atomic_store_explicit(&ch->state, HC_WANT, memory_order_relaxed), hc_want_any = true;
        ch->missed++;
        hc_stat_nochunk++, hc_stat_inplace++;
        return direct;
    }
    if (!all) { hc_stat_inplace++; return direct; }
    hc_stat_mirror++;
    ch->fetches++;
    *buf = ch->buf;
    *off = o - hc_base(c);
    return true;
}

// In-place reboot (exec.c vk_exec_reset): the heap import, its copy, and the storing-shader / guest-write state.
void vk_mem_reset(void) {
    vdyn_reset();
    ngw = 0;
    gw_gen++;
    nuub = 0;
    guest_copy_flush();
    gw_lo = ~0ull;
    gw_hi = 0;
    memset(gw_blocks, 0, sizeof gw_blocks);
    gcopy_gen++;
    hc_free();  // (before the import goes: the copy mirrors it)
    gmem_import_free();
    for (uint64_t c = 0; c < GMEM_SPARSE_CHUNKS; c++)
        gmem_piece_free(gmem_chunk[c].mem, gmem_chunk[c].part);
    for (uint32_t i = 0; i < gmem_sparse_ndead; i++) gmem_piece_free(gmem_sparse_dead[i].mem, gmem_sparse_dead[i].part);
    memset(gmem_chunk, 0, sizeof gmem_chunk);
    gmem_sparse_ndead = 0;
#ifdef _WIN32
    gmem_sparse_nnew = gmem_sparse_ndrop = gmem_sparse_nmem = 0;
    gmem_sparse_retry = 0;
    for (int i = 0; i < GMEM_BACKS; i++) {
        if (gmem_back[i].buf) vmaDestroyBuffer(g_vk.vma, gmem_back[i].buf, gmem_back[i].mem);
        free(gmem_back[i].page);
    }
    memset(gmem_back, 0, sizeof gmem_back);
    for (GmemStored *g = gmem_stored_all, *next; g; g = next) next = g->next, free(g);
    for (uint32_t c = 0; c < GMEM_SPARSE_CHUNKS; c++) free(gmem_stored[c]), gmem_stored[c] = NULL;
    gmem_stored_all = NULL;
    gmem_mirror_n = gmem_nstored = gmem_nstore = gmem_parts = 0;
#endif
    gmem_size = gmem_tried = 0;
    gmem_mapped = false;  // (still mapped until main.c resets guest memory: the dma-buf lives on until then)
    gmem_sparse = false;
}

// ---- (GPU overlap) the global memory the HUD's shaders read, copied at translation
// With the GPU overlap the game's wait on its frame fence returns a frame early, so it may write frame N+2's data
// while the GPU still runs frame N. Constant buffers are copied at translation, but what shaders read through global
// memory (NVN's storage buffers: BOTW's text vertex shader fetches its glyphs that way) was read in place, when the GPU
// got to it: at each change of a button prompt's text, a GPU still on the frame before (Mali-G610) read glyph data the
// game had already rewritten - doubled or shifted letters (X Y B -> T X Y) and the prompt layout's hidden Wii U panes
// ("Tap here", "Wii U GamePad") for a frame or two. In passes into the final image (the HUD and menus), the storage
// buffers a read-only stage has bound (and the bytes after them, gsnap_info) are copied with its constants, and its
// shader reads those ranges from the copy (translate.c GLD, GSNAP_BUFFER_INDEX; the rest in place). Never ranges a
// storing shader has bound (GPU data: gsnap_gpu_note).
// Not only Mali: a desktop GPU that falls behind (1440p at 90-120 fps, NVIDIA) read the speech and item text the same
// way, a frame or two of misplaced letters as the text came up (#263). With the overlap, a dialogue line at the
// Shrine of Resurrection's pedestal on an RTX 5060: 4 of its bound ranges and 98 times the bytes after them rewritten
// before the GPU was done with them, none with the overlap off; with the copies, under 1 ms of CPU in 2 s in the game.
// Every pass, not only the final image (#452): the HUD's button prompt shadows are drawn once into a texture of their
// own from the prompt's text, and at 120 fps that pass read glyph positions the game had already rewritten - a shadow
// out of place for as long as the prompt kept its text. In Kakariko uncapped (RTX 3060) 175.1 -> 173.4 fps, ~1.7 ms of
// CPU in 2 s: every global memory read the game makes is the HUD's.
// Only with the overlap on, on every GPU. SAVAGEWIND_VK_GSNAP=0: off, =1: final image only; =all (default): every pass
// (the vertex data still only the HUD's); SAVAGEWIND_VK_GSNAP_MAX=<KB>: the largest storage buffer copied (1024);
// SAVAGEWIND_DEBUG_GSNAP=1: counts every 2 s.
// GPU data (ranges a storing shader had bound): kept as sorted, merged intervals. When full, the two closest are
// joined (the gap between them counts as GPU data too: fewer copies, never a stale one).
#define GSNAP_GPU_MAX 512
static struct { uint64_t lo, hi; } gsnap_gpu[GSNAP_GPU_MAX];
static int ngsnap_gpu;
static uint64_t gsnap_gpu_stores;  // (debug: storing stages seen)

int gsnap_mode(void) {
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("SAVAGEWIND_VK_GSNAP");
        // (no guest heap for shaders: the copies are all they read of it, with the overlap off too)
        bool no_gmem = getenv("SAVAGEWIND_VK_NO_GMEM") != NULL;
        m = !gpu_overlap() && !no_gmem ? 0 : !e || !strcmp(e, "all") ? 2 : atoi(e) ? 1 : 0;
        LOG("[vk] global memory the HUD reads: %s\n",
            m == 2 ? "copied at translation (every pass, vertex data the HUD's)" : m ? "copied at translation (final image)" : "in place");
    }
    return m;
}

static int gsnap_gpu_find(uint64_t lo) {  // first interval whose hi > lo
    int a = 0, b = ngsnap_gpu;
    while (a < b) { int c = (a + b) / 2; if (gsnap_gpu[c].hi <= lo) a = c + 1; else b = c; }
    return a;
}

static void gsnap_gpu_add(uint64_t lo, uint64_t hi) {
    int i = gsnap_gpu_find(lo);
    if (i < ngsnap_gpu && gsnap_gpu[i].lo <= lo && hi <= gsnap_gpu[i].hi) return;  // (already in)
    if (i > 0 && gsnap_gpu[i - 1].hi == lo) i--;  // (touching on the left)
    int j = i;
    while (j < ngsnap_gpu && gsnap_gpu[j].lo <= hi) j++;  // [i, j): overlapping or touching
    if (j > i) {
        if (gsnap_gpu[i].lo < lo) lo = gsnap_gpu[i].lo;
        if (gsnap_gpu[j - 1].hi > hi) hi = gsnap_gpu[j - 1].hi;
        memmove(&gsnap_gpu[i + 1], &gsnap_gpu[j], (size_t)(ngsnap_gpu - j) * sizeof gsnap_gpu[0]);
        ngsnap_gpu -= j - i - 1;
        gsnap_gpu[i].lo = lo, gsnap_gpu[i].hi = hi;
        return;
    }
    if (ngsnap_gpu == GSNAP_GPU_MAX) {  // full: join every neighbour closer than the median gap (about half), once
        static uint64_t gaps[GSNAP_GPU_MAX];
        int ng = ngsnap_gpu - 1;
        for (int k = 0; k < ng; k++) gaps[k] = gsnap_gpu[k + 1].lo - gsnap_gpu[k].hi;
        int a = 0, b = ng - 1, want = ng / 2;  // (quickselect: the median gap)
        while (a < b) {
            uint64_t piv = gaps[(a + b) / 2];
            int x = a, y = b;
            while (x <= y) {
                while (gaps[x] < piv) x++;
                while (gaps[y] > piv) y--;
                if (x <= y) { uint64_t tmp = gaps[x]; gaps[x] = gaps[y]; gaps[y] = tmp; x++; y--; }
            }
            if (want <= y) b = y; else if (want >= x) a = x; else break;
        }
        uint64_t lim = gaps[want];
        int o = 0;
        for (int k = 1; k < ngsnap_gpu; k++) {
            if (gsnap_gpu[k].lo - gsnap_gpu[o].hi <= lim) gsnap_gpu[o].hi = gsnap_gpu[k].hi;
            else gsnap_gpu[++o] = gsnap_gpu[k];
        }
        ngsnap_gpu = o + 1;
        gsnap_gpu_add(lo, hi);
        return;
    }
    memmove(&gsnap_gpu[i + 1], &gsnap_gpu[i], (size_t)(ngsnap_gpu - i) * sizeof gsnap_gpu[0]);
    gsnap_gpu[i].lo = lo, gsnap_gpu[i].hi = hi;
    ngsnap_gpu++;
}

static void gsnap_gpu_note(int stage) {
    gsnap_gpu_stores++;
    for (int i = 0; i < 16; i++) {
        Range r = st.sbuf[stage][i];
        if (r.addr && r.size) gsnap_gpu_add(r.addr, r.addr + r.size);
    }
}

static bool gsnap_gpu_hit(Range r) {
    int i = gsnap_gpu_find(r.addr);
    return i < ngsnap_gpu && gsnap_gpu[i].lo < r.addr + r.size;
}

// The HUD's vertex and index data copied too (guest_fetch), in passes into the final image: fetches of up to
// SAVAGEWIND_VK_GSNAP_VERTS_MAX KB (64) that no storing shader wrote. Every fetch there copied, with constant buffers
// and fetches in the set of GPU writes waiting for the GPU, cost 30 -> 17 FPS on Mali-G610 and 176 -> 94 fps in
// Kakariko uncapped (RTX 3060); the small ones alone 174.2 -> 176.0 (noise). SAVAGEWIND_VK_GSNAP_VERTS=0: off.
static bool gsnap_verts(void) {
    static int on = -1;
    if (on < 0) on = !getenv("SAVAGEWIND_VK_GSNAP_VERTS") || atoi(getenv("SAVAGEWIND_VK_GSNAP_VERTS"));
    return on && gsnap_mode() && ps.out;
}
static uint64_t gsnap_verts_max(void) {
    static int64_t kb = -1;
    if (kb < 0) { const char *e = getenv("SAVAGEWIND_VK_GSNAP_VERTS_MAX"); kb = e ? atoll(e) : 64; }
    return (uint64_t)kb << 10;
}

static bool gsnap_linear_hit(Range r) {  // (render targets also written into the heap on the GPU: GPU data)
    if (!__atomic_load_n(&nlinear_mem, __ATOMIC_RELAXED)) return false;
    bool hit = false;
    pthread_mutex_lock(&readback_lock);
    for (int i = 0; i < nlinear_mem && !hit; i++)
        hit = r.addr < linear_mem[i].addr + linear_mem[i].size && linear_mem[i].addr < r.addr + r.size;
    pthread_mutex_unlock(&readback_lock);
    return hit;
}

// A compute shader has no constant buffer bindings of its own: the driver's block (cbuf_info, k == 0) gives it their
// addresses and it reads them through global memory, so they were read in place, when the GPU got to the dispatch,
// while every other stage's are copied at translation. With the GPU overlap that can be a frame after the game was
// told the frame is done, and it has reused the memory by then. In the Lost Woods at 240 fps (RTX 5070 Ti, the GPU the
// limit: ~190 fps at 2560x1440, DLSS ultra quality, render scale 125%) the mist's two particle shaders then ran on
// whatever the game had since put where two of their constant buffers were, and marked every particle of the emitter
// dead: the mist flickered, redrawn from nothing in another shape 4 to 6 times a second in play (with the upscaler off
// at 200%, standing still: 24 to 36
// emitters wiped in 35 s, each time with the frame before's dispatch not done when this one was translated).
// So the constant buffers a compute shader reads (the addresses it takes from the driver's block: rows 0x21 + i of
// its cbuf 0, ShaderInfo.cbuf_rows) are copied with the dispatch, one after the other into the buffer bound at
// GSNAP_BUFFER_INDEX, and the driver's block gives it addresses past the heap's window instead, HEAP_BASE +
// maxwell_gmem_size + the copy's place: its global memory reads of those come from that buffer (translate.c GLD),
// at one comparison a read. Not ranges a storing shader had bound: GPU data, which keeps its own address. When none
// is copied, the binding is one empty buffer per submission, as gsnap_info's.
// In play there, the copies on and off every 10 s in one run: 194.7 fps with them and 193.3 without (median frame
// 5.07 and 5.11 ms), 186 KB in ~195 copies a frame, 0.018 ms of the render thread. No emitter wiped with them.
// (Tried first: the shader walking a table of the copied ranges at every read, as the HUD's shaders do. With every
// bound buffer copied, 190 -> 170 fps, 2.2 MB in 250 copies a frame and a fifth more GPU time in the dispatches; with
// only the buffers read and the table skipped for reads outside the span they lie in, 187.6 -> 183.6.)
// Storage buffers of a storing compute shader through VRAM copies (gsnap_cs_w): before the dispatch their contents
// are copied into a device-local range of our ring, the shader reads and writes them there, and after it they are
// copied back into the imported heap in block (a scattered store across PCIe costs ~45 ns). The range is bound at
// GSNAP_BUFFER_INDEX (its addresses are past the heap's window, as the constant buffers' copies) and is laid out
// after those constants: each slot aligned to 256, its bytes and GSNAP_W_GAP after it. SAVAGEWIND_OPT_ON=gsnap_cs_w=<mask>
// and maxwell_gmem_snap_w decide the shader's translation; SAVAGEWIND_VK_GSNAP_CS_W_CHECK=1 compares each dispatch
// with the in-place one in a debug frame.
#define GSNAP_W_CHUNK (4ull << 20)
#define GSNAP_W_GAP 256
#define GSNAP_W_CHECK (4ull << 20)
#define GSNAP_W_SLOTS 12

typedef struct {
    int slot;
    uint64_t addr, size;
    VkBuffer buf;
    VkDeviceSize off;
    uint64_t voff;  // (offset in the VRAM range: set by gsnap_cs_prepare)
} GsnapWSlot;
static struct { int n; GsnapWSlot s[GSNAP_W_SLOTS]; } gsnap_w_plan;

// (device-local chunks reused once every submission that used them is done, as vk_transient)
typedef struct { VkBuffer buf; VmaAllocation mem; uint64_t size, used, seq; } GsnapWChunk;
static GsnapWChunk *gsnap_w_chunks;
static int gsnap_w_nch, gsnap_w_active = -1;

static bool gsnap_cs_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("SAVAGEWIND_VK_GSNAP_CS") || atoi(getenv("SAVAGEWIND_VK_GSNAP_CS"));
    return on != 0;
}

static bool gsnap_w_row(const ShaderInfo *si, int row) {  // the shader reads vec4 row of c0
    return (si->cbuf_rows_all & 1) || ((si->cbuf_rows[0][row >> 6] >> (row & 63)) & 1);
}

static bool gsnap_w_overlap(const ShaderInfo *si, int self, uint64_t addr, uint64_t size) {
    for (int j = 0; j < 16; j++) {  // (the dispatch's other storage buffers, chosen ones included)
        if (j == self) continue;
        Range r = st.sbuf[5][j];
        if (!r.addr || !r.size) continue;
        if (addr < r.addr + r.size && r.addr < addr + size) return true;
    }
    for (uint32_t m = si->cbuf_mask >> 3; m; m &= m - 1) {  // (hardware constant buffers read, as df_ranges)
        int i = __builtin_ctz(m);
        if (i >= 18) break;
        Range r = st.ubuf[5][i];
        if (!r.addr) continue;
        uint64_t sz = r.size ? r.size : 0x20000;
        if (addr < r.addr + sz && r.addr < addr + size) return true;
    }
    if (!si->uses_gmem) return false;
    for (int i = 0; i < 16; i++) {  // (constant buffers read through c0 rows 0x21 + i, as df_ranges)
        if (!gsnap_w_row(si, 0x21 + i)) continue;
        Range r = st.ubuf[5][i];
        if (!r.addr) continue;
        if (!r.size) return true;  // (unbounded here: never overlap it)
        if (addr < r.addr + r.size && r.addr < addr + size) return true;
    }
    return false;
}

bool gsnap_cs_w_plan(const ShaderInfo *si) {
    memset(&gsnap_w_plan, 0, sizeof gsnap_w_plan);
    if (!maxwell_gmem_snap_w) return false;
    uint32_t mask = (uint32_t)OPT_VAL(GSNAP_CS_W) & 0xfffu;
    if (!mask) return false;
    if (!si->writes_gmem) return false;
    if (!gsnap_cs_on()) return false;
    uint64_t lo = HEAP_BASE, hi = HEAP_BASE + kernel_heap_size();
    GsnapWSlot cand[GSNAP_W_SLOTS];
    int n = 0;
    for (int i = 0; i <= 11; i++) {
        if (!(mask >> i & 1)) continue;
        if (!gsnap_w_row(si, 0x31 + i)) continue;
        Range q = st.sbuf[5][i];
        if (!q.addr || !q.size || (q.addr & 3) || (q.size & 3) || q.size > 0x10000) continue;
        if (q.addr < lo || q.addr + q.size > hi) continue;
        VkBuffer buf;
        VkDeviceSize off;
        if (!guest_direct(q.addr, q.size, &buf, &off)) continue;
        cand[n++] = (GsnapWSlot){.slot = i, .addr = q.addr, .size = q.size, .buf = buf, .off = off};
    }
    if (!n) return false;
    for (int k = 0; k < n; k++)
        if (gsnap_w_overlap(si, cand[k].slot, cand[k].addr, cand[k].size)) return false;
    memcpy(gsnap_w_plan.s, cand, (size_t)n * sizeof cand[0]);
    gsnap_w_plan.n = n;
    return true;
}

static int gsnap_w_new_chunk(void) {
    gsnap_w_chunks = realloc(gsnap_w_chunks, (gsnap_w_nch + 1) * sizeof *gsnap_w_chunks);
    GsnapWChunk *c = &gsnap_w_chunks[gsnap_w_nch];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GSNAP_W_CHUNK,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, NULL));
    c->size = GSNAP_W_CHUNK;
    return gsnap_w_nch++;
}

static void gsnap_w_ring_alloc(uint64_t size, VkBuffer *buf, uint64_t *off) {
    uint64_t pending = vk_pending_seq();
    if (gsnap_w_active >= 0) {
        GsnapWChunk *c = &gsnap_w_chunks[gsnap_w_active];
        uint64_t o = (c->used + 255) & ~255ull;
        if (o + size <= c->size) {
            c->used = o + size;
            c->seq = pending;
            *buf = c->buf, *off = o;
            return;
        }
    }
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < gsnap_w_nch; i++)
        if (i != gsnap_w_active && gsnap_w_chunks[i].seq <= done && gsnap_w_chunks[i].size >= size) { pick = i; break; }
    if (pick < 0) pick = gsnap_w_new_chunk();
    gsnap_w_active = pick;
    gsnap_w_chunks[pick].used = size;
    gsnap_w_chunks[pick].seq = pending;
    *buf = gsnap_w_chunks[pick].buf, *off = 0;
}

static void gsnap_cs_copy_constants(uint8_t *dst, const Range r[16], const uint64_t at[16]) {
    for (int i = 0; i < 16; i++) {
        if (!r[i].size) continue;
        uint64_t padded = (r[i].size + 15) & ~15ull;
        memcpy(dst + at[i], (const void *)(uintptr_t)r[i].addr, r[i].size);
        memset(dst + at[i] + r[i].size, 0, padded - r[i].size);
        gsnap_cs.addr[i] = HEAP_BASE + maxwell_gmem_size + at[i];
    }
}

// Only with the overlap on (maxwell_gmem_snap). SAVAGEWIND_VK_GSNAP_CS=0: off (read in place, as before).
void gsnap_cs_prepare(const ShaderInfo *si) {  // (dispatch_compute, before the stage's set is made)
    bool on = gsnap_cs_on();
    memset(&gsnap_cs, 0, sizeof gsnap_cs);
    if (!si->uses_gmem || !maxwell_gmem_snap) return;  // (its translation has no such buffer)
    uint64_t lo = HEAP_BASE, hi = HEAP_BASE + kernel_heap_size(), ctotal = 0, at[16];
    Range r[16] = {{0}};
    uint32_t read = !on ? 0 : si->cbuf_rows_all & 1 ? 0xffff : (uint32_t)(si->cbuf_rows[0][0] >> 0x21) & 0xffff;
    for (int i = 0; i < 16 && read >> i; i++) {
        Range q = st.ubuf[5][i];
        if (!(read >> i & 1) || !q.addr || !q.size || (q.addr & 3) || q.addr < lo || q.addr >= hi) continue;
        if (q.size > 0x10000) q.size = 0x10000;  // (a constant buffer's most: 16 of them fill GSNAP_CS_SPAN)
        if (q.addr + q.size > hi) q.size = hi - q.addr;
        q.size &= ~3ull;
        if (!q.size || gsnap_gpu_hit(q) || gsnap_linear_hit(q)) continue;
        r[i] = q, at[i] = ctotal;
        ctotal += (q.size + 15) & ~15ull;
    }
    bool w = gsnap_w_plan.n > 0;
    uint64_t total = ctotal;
    if (w) {
        for (int k = 0; k < gsnap_w_plan.n; k++) {
            total = (total + 255) & ~255ull;
            gsnap_w_plan.s[k].voff = total;
            total += gsnap_w_plan.s[k].size + GSNAP_W_GAP;
        }
        if (total > GSNAP_CS_SPAN) {  // (no room: the constants-only copy, in place, as before)
            memset(&gsnap_w_plan, 0, sizeof gsnap_w_plan);
            w = false;
        }
    }
    if (!w) {
        if (!ctotal) {
            static uint64_t eseq = ~0ull;
            static VkDescriptorBufferInfo ebi;
            uint64_t sq = vk_pending_seq();
            if (eseq != sq) {
                VkSpan e = vk_transient(16, 256);
                memset(e.ptr, 0, 16);
                ebi = (VkDescriptorBufferInfo){e.buf, e.off, 16};
                eseq = sq;
            }
            gsnap_cs.bi = ebi;
            return;
        }
        VkSpan span = vk_transient(ctotal, 256);
        gsnap_cs_copy_constants((uint8_t *)span.ptr, r, at);
        gsnap_cs.bi = (VkDescriptorBufferInfo){span.buf, span.off, ctotal};
        return;
    }
    VkBuffer vbuf;
    uint64_t voff;
    gsnap_w_ring_alloc(total, &vbuf, &voff);
    VkSpan span = vk_transient(total, 256);
    gsnap_cs_copy_constants((uint8_t *)span.ptr, r, at);
    for (int k = 0; k < gsnap_w_plan.n; k++) {
        GsnapWSlot *s = &gsnap_w_plan.s[k];
        memset((uint8_t *)span.ptr + s->voff + s->size, 0, GSNAP_W_GAP);
    }
    VkCommandBuffer cb = vk_cmd();
    if (ctotal)
        rec_CmdCopyBuffer(cb, span.buf, vbuf, 1,
                          &(VkBufferCopy){.srcOffset = span.off, .dstOffset = voff, .size = ctotal});
    for (int k = 0; k < gsnap_w_plan.n; k++) {  // (the gaps from the transient; the slots never from it)
        GsnapWSlot *s = &gsnap_w_plan.s[k];
        rec_CmdCopyBuffer(cb, span.buf, vbuf, 1,
                          &(VkBufferCopy){.srcOffset = span.off + s->voff + s->size, .dstOffset = voff + s->voff + s->size,
                                          .size = GSNAP_W_GAP});
    }
    for (int k = 0; k < gsnap_w_plan.n; k++) {  // (each slot's bytes only from the heap)
        GsnapWSlot *s = &gsnap_w_plan.s[k];
        rec_CmdCopyBuffer(cb, s->buf, vbuf, 1,
                          &(VkBufferCopy){.srcOffset = s->off, .dstOffset = voff + s->voff, .size = s->size});
    }
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT};
    rec_CmdPipelineBarrier2(cb, &(VkDependencyInfo){.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                                    .pMemoryBarriers = &mb});
    gsnap_cs.bi = (VkDescriptorBufferInfo){vbuf, voff, total};
    uint64_t bytes = 0;
    for (int k = 0; k < gsnap_w_plan.n; k++) {
        GsnapWSlot *s = &gsnap_w_plan.s[k];
        gsnap_cs.saddr[s->slot] = HEAP_BASE + maxwell_gmem_size + s->voff;
        bytes += s->size;
    }
    if (g_debug_frame)
        LOG("[gsnap-w] cs %llx: %d buffers, %llu bytes\n", (unsigned long long)st.program->stages[5].code_addr,
            gsnap_w_plan.n, (unsigned long long)bytes);
}

void gsnap_cs_finish(VkCommandBuffer cb) {
    if (!gsnap_w_plan.n) return;
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
    rec_CmdPipelineBarrier2(cb, &(VkDependencyInfo){.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                                    .pMemoryBarriers = &mb});
    for (int k = 0; k < gsnap_w_plan.n; k++) {
        GsnapWSlot *s = &gsnap_w_plan.s[k];
        rec_CmdCopyBuffer(cb, gsnap_cs.bi.buffer, s->buf, 1,
                          &(VkBufferCopy){.srcOffset = gsnap_cs.bi.offset + s->voff, .dstOffset = s->off, .size = s->size});
    }
    memset(&gsnap_w_plan, 0, sizeof gsnap_w_plan);
    memset(gsnap_cs.saddr, 0, sizeof gsnap_cs.saddr);
}

typedef struct {
    uint64_t cs;         // (the shader's address in the dispatch)
    int slot;
    VkBuffer buf;        // (the heap buffer the slot lies in)
    VkDeviceSize off;
    uint64_t size, gap;
    uint64_t hoff;       // (the first snapshot in the host buffer: the VRAM one)
    uint64_t hoff2;      // (the second snapshot in the host buffer: the in-place one)
} GsnapWCheckRec;
static struct {
    VkBuffer buf;
    VmaAllocation mem;
    uint8_t *ptr;
    GsnapWCheckRec *rec;
    int n, cap, dispatches;
    int cur_lo, cur_n;   // (the records of the current dispatch)
    uint64_t used;
} gsnap_w_check;

bool gsnap_cs_check_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SAVAGEWIND_VK_GSNAP_CS_W_CHECK");
        on = e && atoi(e) != 0;
    }
    return on && g_debug_frame && gsnap_w_plan.n > 0;
}

void gsnap_cs_check_copy(VkCommandBuffer cb) {
    if (!gsnap_w_plan.n) return;
    if (!gsnap_w_check.buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GSNAP_W_CHECK,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gsnap_w_check.buf, &gsnap_w_check.mem, &info));
        gsnap_w_check.ptr = info.pMappedData;
    }
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
    rec_CmdPipelineBarrier2(cb, &(VkDependencyInfo){.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                                    .pMemoryBarriers = &mb});
    VkBufferCopy copies[GSNAP_W_SLOTS];
    GsnapWCheckRec recs[GSNAP_W_SLOTS];
    int n = 0;
    uint64_t cs = st.program->stages[5].code_addr;
    for (int k = 0; k < gsnap_w_plan.n; k++) {
        GsnapWSlot *s = &gsnap_w_plan.s[k];
        uint64_t need = s->size + GSNAP_W_GAP;
        if (gsnap_w_check.used + need + s->size > GSNAP_W_CHECK) continue;
        uint64_t hoff = gsnap_w_check.used;
        gsnap_w_check.used += need;
        uint64_t hoff2 = gsnap_w_check.used;
        gsnap_w_check.used += s->size;
        copies[n] = (VkBufferCopy){.srcOffset = gsnap_cs.bi.offset + s->voff, .dstOffset = hoff, .size = need};
        recs[n] = (GsnapWCheckRec){.cs = cs, .slot = s->slot, .buf = s->buf, .off = s->off, .size = s->size,
                                   .gap = GSNAP_W_GAP, .hoff = hoff, .hoff2 = hoff2};
        n++;
    }
    gsnap_w_check.cur_lo = gsnap_w_check.n;
    gsnap_w_check.cur_n = n;
    if (n) {
        rec_CmdCopyBuffer(cb, gsnap_cs.bi.buffer, gsnap_w_check.buf, (uint32_t)n, copies);
        if (gsnap_w_check.n + n > gsnap_w_check.cap) {
            gsnap_w_check.cap = gsnap_w_check.cap ? gsnap_w_check.cap * 2 : 64;
            while (gsnap_w_check.cap < gsnap_w_check.n + n) gsnap_w_check.cap *= 2;
            gsnap_w_check.rec = realloc(gsnap_w_check.rec, (size_t)gsnap_w_check.cap * sizeof *gsnap_w_check.rec);
        }
        memcpy(gsnap_w_check.rec + gsnap_w_check.n, recs, (size_t)n * sizeof recs[0]);
        gsnap_w_check.n += n;
    }
    gsnap_w_check.dispatches++;
    memset(&gsnap_w_plan, 0, sizeof gsnap_w_plan);
    memset(gsnap_cs.saddr, 0, sizeof gsnap_cs.saddr);
}

void gsnap_cs_check_inplace(VkCommandBuffer cb) {
    if (!gsnap_w_check.cur_n) return;
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
    rec_CmdPipelineBarrier2(cb, &(VkDependencyInfo){.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                                    .pMemoryBarriers = &mb});
    for (int i = 0; i < gsnap_w_check.cur_n; i++) {
        const GsnapWCheckRec *r = &gsnap_w_check.rec[gsnap_w_check.cur_lo + i];
        rec_CmdCopyBuffer(cb, r->buf, gsnap_w_check.buf, 1,
                          &(VkBufferCopy){.srcOffset = r->off, .dstOffset = r->hoff2, .size = r->size});
    }
    gsnap_w_check.cur_n = 0;
}

void gsnap_cs_check_report(void) {
    if (!gsnap_w_check.n) return;
    renderer_flush();
    vmaInvalidateAllocation(g_vk.vma, gsnap_w_check.mem, 0, VK_WHOLE_SIZE);
    int buffers = 0, differ = 0, past = 0;
    for (int i = 0; i < gsnap_w_check.n; i++) {
        const GsnapWCheckRec *r = &gsnap_w_check.rec[i];
        const uint8_t *a = gsnap_w_check.ptr + r->hoff;
        const uint8_t *b = gsnap_w_check.ptr + r->hoff2;
        buffers++;
        uint64_t diff = 0, first = 0;
        for (uint64_t k = 0; k < r->size; k++) {
            if (a[k] == b[k]) continue;
            if (!diff) first = k;
            diff++;
        }
        if (diff) {
            differ++;
            LOG("[gsnap-w] differ cs %llx slot %d: %llu bytes from +%llu\n", (unsigned long long)r->cs, r->slot,
                (unsigned long long)diff, (unsigned long long)first);
        }
        bool nz = false;
        for (uint64_t k = 0; k < r->gap && !nz; k++)
            if (a[r->size + k]) nz = true;
        if (nz) past++;
    }
    LOG("[gsnap-w] check: %d dispatches, %d buffers, %d differ, %d written past their size\n", gsnap_w_check.dispatches,
        buffers, differ, past);
    gsnap_w_check.n = 0;
    gsnap_w_check.dispatches = 0;
    gsnap_w_check.cur_lo = 0;
    gsnap_w_check.cur_n = 0;
    gsnap_w_check.used = 0;
}

// The ranges a read-only stage's global memory reads are copied from (translate.c GLD: up to GSNAP_N): its storage
// buffers, each with SAVAGEWIND_VK_GSNAP_EXT bytes after it. BOTW's HUD text shader reads its glyphs past the size its storage
// buffer is bound with: copied at the bound size (~500 bytes) the prompt still broke, with the bytes after it it
// didn't. (Where that reaches GPU data, the bound size only.) In every pass; SAVAGEWIND_VK_GSNAP=1: passes into the
// final image only. SAVAGEWIND_VK_GSNAP_EXT=<KB>: the bytes after (16).
#define GSNAP_N 4
VkDescriptorBufferInfo gsnap_info(int stage) {
    if (stage == 5) return gsnap_cs.bi;  // (a compute shader's constant buffers: gsnap_cs_prepare)
    static struct { uint64_t seq; int n; Range r[GSNAP_N]; VkDescriptorBufferInfo bi; } cache[32];
    static int cpos;
    static uint64_t maxsz, ext, t_log;
    static uint64_t n_draw, n_other, n_copy, n_bytes, n_reuse, n_skip, n_short, n_ns;
    static int dbg = -1;
    if (!maxsz) {
        const char *e = getenv("SAVAGEWIND_VK_GSNAP_MAX"), *x = getenv("SAVAGEWIND_VK_GSNAP_EXT");
        maxsz = (e && atoi(e) > 0 ? (uint64_t)atoi(e) : 1024) << 10;
        ext = (x && atoi(x) >= 0 ? (uint64_t)atoi(x) : 16) << 10;
        dbg = getenv("SAVAGEWIND_DEBUG_GSNAP") != NULL;
    }
    int m = gsnap_mode();
    // (without a guest heap for shaders, #1375, the copies are all they read of it: the texts' glyphs, the HUD's; every
    // pass, the window being the game's heap)
    bool here = m && (m == 2 || ps.out || gmem_none) && (stage == 0 || stage == 1) && (gmem_size || gmem_none);
    if (!here) {  // (no copies here: one empty table per submission, the shader looks at none of it)
        if (m && (stage == 0 || stage == 1)) n_other++;
        static uint64_t eseq = ~0ull;
        static VkDescriptorBufferInfo ebi;
        uint64_t sq = vk_pending_seq();
        if (eseq != sq) {
            VkSpan e = vk_transient(GSNAP_N * 16 + 16, 256);
            memset(e.ptr, 0, GSNAP_N * 16 + 16);
            ebi = (VkDescriptorBufferInfo){e.buf, e.off, GSNAP_N * 16 + 16};
            eseq = sq;
        }
        return ebi;
    }
    uint64_t t_in = dbg ? SDL_GetTicksNS() : 0;
    uint64_t lo = HEAP_BASE, hi = HEAP_BASE + (gmem_size ? gmem_size : (kernel_heap_size() + 0xFFFF) & ~0xFFFFull);
    Range r[GSNAP_N];
    int n = 0;
    n_draw++;
    for (int i = 0; i < 16 && n < GSNAP_N; i++) {
        Range q = st.sbuf[stage][i];
        if (!q.addr || !q.size) continue;
        if (q.size > maxsz || (q.addr & 3) || q.addr < lo || q.addr + q.size > hi || gsnap_gpu_hit(q) || gsnap_linear_hit(q)) {
            n_skip++;
            continue;
        }
        Range x = {q.addr, q.size + ext};
        if (x.addr + x.size > hi) x.size = hi - x.addr;
        if (ext && (gsnap_gpu_hit(x) || gsnap_linear_hit(x))) { x = q; n_short++; }
        x.size = (x.size + 3) & ~3ull;
        if (x.addr + x.size > hi) x.size = (hi - x.addr) & ~3ull;
        r[n++] = x;
    }
    uint64_t seq = vk_pending_seq();
    for (int c = 0; c < 32; c++)  // (the same ranges again in this submission: the same copy)
        if (cache[c].seq == seq && cache[c].n == n && !memcmp(cache[c].r, r, sizeof r[0] * (size_t)n)) {
            n_reuse++;
            if (dbg) n_ns += SDL_GetTicksNS() - t_in;
            return cache[c].bi;
        }
    uint64_t hdr = GSNAP_N * 16, total = hdr;
    for (int k = 0; k < n; k++) total += (r[k].size + 15) & ~15ull;
    if (!n) total += 16;
    VkSpan span = vk_transient(total, 256);
    uint32_t *h = (uint32_t *)span.ptr;
    memset(h, 0, hdr);
    uint64_t at = hdr;
    for (int k = 0; k < n; k++) {
        uint64_t padded = (r[k].size + 15) & ~15ull;
        h[k * 4 + 0] = (uint32_t)((r[k].addr - HEAP_BASE) >> 2);
        h[k * 4 + 1] = (uint32_t)(r[k].size >> 2);
        h[k * 4 + 2] = (uint32_t)((at - hdr) >> 2);
        memcpy((uint8_t *)span.ptr + at, (const void *)(uintptr_t)r[k].addr, r[k].size);
        memset((uint8_t *)span.ptr + at + r[k].size, 0, padded - r[k].size);
        at += padded;
        n_copy++;
        n_bytes += r[k].size;
    }
    h[3] = (uint32_t)n;  // (gs_r[0].w: the shader looks at this many)
    if (!n) memset((uint8_t *)span.ptr + hdr, 0, 16);
    VkDescriptorBufferInfo bi = {span.buf, span.off, total};
    cache[cpos].seq = seq;
    cache[cpos].n = n;
    memcpy(cache[cpos].r, r, sizeof r[0] * (size_t)n);
    cache[cpos].bi = bi;
    cpos = (cpos + 1) & 31;
    if (dbg) {
        uint64_t now = SDL_GetTicksNS();
        n_ns += now - t_in;
        if (!t_log) t_log = now;
        if (now - t_log > 2000000000ull) {
            LOG("[gsnap] 2 s: %llu HUD draws, %llu elsewhere; %llu ranges copied (%.2f MB), %llu reused, %llu skipped, %llu not "
                "extended (GPU data after); %llu storing shaders, GPU data in %d ranges; %.2f ms CPU\n",
                (unsigned long long)n_draw, (unsigned long long)n_other, (unsigned long long)n_copy, n_bytes / 1048576.0,
                (unsigned long long)n_reuse, (unsigned long long)n_skip, (unsigned long long)n_short,
                (unsigned long long)gsnap_gpu_stores, ngsnap_gpu, n_ns / 1e6);
            gsnap_gpu_stores = 0;
            n_draw = n_other = n_copy = n_bytes = n_reuse = n_skip = n_short = n_ns = 0;
            t_log = now;
        }
    }
    return bi;
}
