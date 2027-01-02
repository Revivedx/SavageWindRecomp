// Vulkan device, window, swapchain and presentation (counterpart of the window/present half of metal.m).
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <malloc.h>
#endif

#include "../../benchopt.h"
#include "../../collectibles.h"
#include "../../framepace.h"
#include "../../hash.h"
#include "../../imageload.h"
#include "../../paths.h"
#include "../../platform.h"
#include "../../kernel.h"
#include "../../perfmon.h"
#include "../../perfcount.h"
#include "../../prof.h"
#include "../../settings.h"
#include "../../start_watch.h"
#include "../../gpu_select.h"
#include "../../ui/menu.h"
#include "../../window_size.h"
#include "../precompile.h"
#include "mvec.h"
#include "raytrace.h"
#include "vk.h"
#include "shaders.h"
#include "vram.h"
#include "record.h"
#include "vk13.h"
#include "cache_gate.h"
#include "heap_marker.h"
#include "dummy_depth.h"
#include "feedback_intel.h"
#include "pre_unread.h"
#include "fsr_api.h"
#include "xess.h"
#include "../output_scale.h"
#include "../renderer.h"
#include "dlss.h"
#include "hdr_session.h"

// SAVAGEWIND_VK_API12=1: the driver used as a Vulkan 1.2 one (api12_usable below)
static int api12_forced(void) {  // (0: no, 1: yes, 2: and without dynamic rendering)
    static int on = -1;
    if (on < 0) { const char *e = getenv("SAVAGEWIND_VK_API12"); on = e && *e && strcmp(e, "0") ? (e[0] == '2' ? 2 : 1) : 0; }
    return on;
}

#ifdef _WIN32  // (kernel32; windows.h itself clashes with names used here)
__declspec(dllimport) int __stdcall MoveFileExA(const char *from, const char *to, unsigned long flags);
#define MOVEFILE_REPLACE_EXISTING 0x1
#define MOVEFILE_WRITE_THROUGH 0x8
#endif

VkG g_vk;
static SDL_Window *window;
static atomic_bool ui_ready;
static VkDebugUtilsMessengerEXT messenger;
uint64_t g_addr_report_lo, g_addr_report_hi;  // (SAVAGEWIND_VK_ADDR_REPORT)
uint64_t renderer_present_count(void);
static bool g_m5;     // maintenance5 enabled (the pipeline cache's header: pc_header)
static bool g_cs_ext;  // VK_EXT_swapchain_colorspace: HDR10 swapchains can be made (the HDR section below)
static bool g_portability;  // VK_KHR_portability_enumeration: the instance lists portability drivers (MoltenVK)
static char g_video_driver[32];  // SDL's video driver for this window: "wayland", "x11", ...
static char g_driver_name[128];  // Vulkan driver, for the HDR10 log
static char g_driver_info[256];
static float g_hdr_headroom;  // SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 0 until the compositor says
static bool g_hdr_display;    // the display's own HDR flag, before Video > HDR overrides it
static float sc_hdr_headroom = -1.f;  // the headroom the current swapchain was made with
static int sc_hdr_display = -1;
#ifdef __linux__
static bool g_gamescope_session;  // GAMESCOPE_WAYLAND_DISPLAY or XDG_CURRENT_DESKTOP=gamescope
static int g_gamescope_wsi_status = HDR_GS_WSI_UNSET;
static atomic_int g_gamescope_hdr = -1;  // -1: unprobed, 0: no HDR10 ST2084 format, 1: HDR10 ST2084 exposed
#endif

// ================================================================== instance / device
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)user;
    if (type & VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT) {  // (SAVAGEWIND_VK_ADDR_REPORT)
        extern uint64_t g_addr_report_lo, g_addr_report_hi;
        const VkDeviceAddressBindingCallbackDataEXT *ab = NULL;
        for (const VkBaseInStructure *x = d->pNext; x; x = x->pNext)
            if (x->sType == VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT) ab = (const void *)x;
        if (ab && ab->baseAddress < g_addr_report_hi && ab->baseAddress + ab->size > g_addr_report_lo)
            LOG("[vkaddr] %s %#llx+%#llx %s obj type %d handle %#llx (frame %llu)\n",
                ab->bindingType == VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT ? "bind" : "unbind", (unsigned long long)ab->baseAddress,
                (unsigned long long)ab->size, (ab->flags & VK_DEVICE_ADDRESS_BINDING_INTERNAL_OBJECT_BIT_EXT) ? "internal" : "",
                d->objectCount ? (int)d->pObjects[0].objectType : -1, d->objectCount ? (unsigned long long)d->pObjects[0].objectHandle : 0ull,
                (unsigned long long)renderer_present_count());
        return VK_FALSE;
    }
    static int n;
    if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT && n++ < 500) {
        LOG("[vk] %s\n", d->pMessage);
        // SAVAGEWIND_VK_VALIDATION_BT=1: the call stack of each error (with SAVAGEWIND_VK_RECORDER=0 it is the caller's)
        static int bt = -1;
        if (bt < 0) bt = getenv("SAVAGEWIND_VK_VALIDATION_BT") != NULL;
        if (bt && sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) plat_print_backtrace();
    }
    return VK_FALSE;
}

#ifdef _WIN32  // (VK_EXT_full_screen_exclusive: its header, vulkan_win32.h, needs windows.h)
typedef struct { VkStructureType sType; void *pNext; int fullScreenExclusive; } FullScreenExclusiveInfo;
static bool g_surface_caps2, g_fse_control;  // (create_swapchain)
#endif

// SAVAGEWIND_VK_VALIDATION=1: Khronos validation layer (MSYS2 package vulkan-validation-layers)
static void create_instance(void) {
#ifdef __APPLE__
    // MoltenVK: let Metal compile shaders with all its threads (macOS 13.3+). Every new pipeline is a whole Metal
    // compile there (no graphics pipeline libraries), its draws skipped until it's done: first-seen materials showed up
    // late. (Read when the driver loads, just below; an MVK_CONFIG_* set by the player wins.)
    setenv("MVK_CONFIG_SHOULD_MAXIMIZE_CONCURRENT_COMPILATION", "1", 0);
#endif
    Uint32 n_sdl = 0;
    const char *const *sdl_ext = SDL_Vulkan_GetInstanceExtensions(&n_sdl);
    const char *ext[28];
    uint32_t n_ext = 0;
    for (Uint32 i = 0; i < n_sdl && n_ext < 14; i++) ext[n_ext++] = sdl_ext[i];
    {   // the HDR10 colour space of an HDR swapchain (Video > HDR) comes with VK_EXT_swapchain_colorspace
        uint32_t nie = 0;
        vkEnumerateInstanceExtensionProperties(NULL, &nie, NULL);
        VkExtensionProperties *ie = calloc(nie ? nie : 1, sizeof *ie);
        vkEnumerateInstanceExtensionProperties(NULL, &nie, ie);
        bool portability = false;  // (MoltenVK: a portability driver, listed only when the instance asks for those)
        for (uint32_t i = 0; i < nie; i++) {
            if (!strcmp(ie[i].extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) g_cs_ext = true;
            if (!strcmp(ie[i].extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) portability = true;
#ifdef _WIN32
            if (!strcmp(ie[i].extensionName, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) g_surface_caps2 = true;
#endif
        }
        if (g_cs_ext) ext[n_ext++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;
#ifdef _WIN32
        if (g_surface_caps2) ext[n_ext++] = VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME;
#endif
#ifdef __APPLE__  // (elsewhere the loader lists it too, and it would bring in layered drivers - Mesa's Dozen on Windows)
        if (portability) ext[n_ext++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME, g_portability = true;
#else
        (void)portability;
#endif
        free(ie);
    }
    const char **ngx_ext = NULL;
    unsigned n_ngx_ext = 0;
    vk_dlss_required_instance_extensions(&ngx_ext, &n_ngx_ext);
    for (unsigned i = 0; i < n_ngx_ext && n_ext < sizeof(ext) / sizeof(ext[0]); i++) {
        bool duplicate = false;
        for (uint32_t j = 0; j < n_ext; j++) duplicate |= !strcmp(ext[j], ngx_ext[i]);
        if (!duplicate) ext[n_ext++] = ngx_ext[i];
    }
    // Intel XeSS's instance extensions, and its lowest Vulkan API version (xess.h; a no-op without libxess.dll)
    const char *const *xess_iext = NULL;
    uint32_t n_xess_iext = 0, xess_api = 0;
    xess_required_instance_extensions(&xess_iext, &n_xess_iext, &xess_api);
    for (uint32_t i = 0; i < n_xess_iext && n_ext < sizeof(ext) / sizeof(ext[0]); i++) {
        bool duplicate = false;
        for (uint32_t j = 0; j < n_ext; j++) duplicate |= !strcmp(ext[j], xess_iext[i]);
        if (!duplicate) ext[n_ext++] = xess_iext[i];
    }
    bool validate = getenv("SAVAGEWIND_VK_VALIDATION") != NULL;
    // (debugging) SAVAGEWIND_VK_ADDR_REPORT=<lo>-<hi> (hex GPU addresses): every bind and unbind of GPU memory in that
    // range ("[vkaddr]"), to name what a device fault's address was
    const char *ar = getenv("SAVAGEWIND_VK_ADDR_REPORT");
    if (ar) sscanf(ar, "%llx-%llx", (unsigned long long *)&g_addr_report_lo, (unsigned long long *)&g_addr_report_hi);
    if (validate || ar) ext[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    // The release as the application's and engine's version ("0.4.1-alpha.4": 0.4.104): drivers keep their shader
    // caches per application, and with one version for every release AMD's Windows driver reused what it had cached
    // for Alpha 2 in Alpha 3, built for another setup - a black window until the player reset that cache (#85)
    extern const char *rt_version(void);  // runtime/ui/launcher.mm
    unsigned vmaj = 0, vmin = 0, vpatch = 0, vpre = 0;
    sscanf(rt_version(), "%u.%u.%u-%*[a-z].%u", &vmaj, &vmin, &vpatch, &vpre);
    uint32_t ver = VK_MAKE_API_VERSION(0, vmaj, vmin, vpatch * 100 + vpre);
    char engine[64];  // (the release in the engine's name too: whichever of the two a driver keys its cache on)
    snprintf(engine, sizeof engine, "Savage Wind %s", rt_version());
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "Savage Wind",
                             .applicationVersion = ver, .pEngineName = engine, .engineVersion = ver,
                             .apiVersion = api12_forced() ? VK_API_VERSION_1_2 : VK_API_VERSION_1_3};
    LOG("[vk] application version %u.%u.%u (Savage Wind %s)\n", vmaj, vmin, vpatch * 100 + vpre, rt_version());
    if (xess_api > app.apiVersion) {  // (XeSS's lowest Vulkan API version, when libxess.dll is next to the game)
        app.apiVersion = xess_api;
        LOG("[vk] XeSS raises the application's Vulkan API version to %u.%u.%u\n", VK_API_VERSION_MAJOR(xess_api),
            VK_API_VERSION_MINOR(xess_api), VK_API_VERSION_PATCH(xess_api));
    }
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                               .flags = g_portability ? VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR : 0,
                               .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext,
                               .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = layers};
#ifdef __linux__
    // RADV's forced half-rate shading (the Steam Deck's "Half Rate Shading": RADV_FORCE_VRS_CONFIG_FILE names a file
    // holding 2x2, RADV_FORCE_VRS the rate itself) is not wanted here. The driver leaves out pipelines whose fragment
    // shader reads gl_FragCoord, which every translated shader did for Maxwell's interpolation, so the switch never
    // did anything; with the shaders that no longer read it (translate.c ipa_track) it took effect: the world shaded
    // in 2x2 blocks and the HUD too (drawn with w != 1, which the driver takes for 3D), the frame's GPU time the same
    // (castle, frozen frame: 10.8 ms either way). Taken out of the environment before the driver reads it.
    // SAVAGEWIND_VK_DRIVER_VRS=1: left in.
    if (!getenv("SAVAGEWIND_VK_DRIVER_VRS") && (getenv("RADV_FORCE_VRS_CONFIG_FILE") || getenv("RADV_FORCE_VRS"))) {
        LOG("[vk] the driver's forced shading rate (RADV_FORCE_VRS%s) is not used: shading stays at full rate\n",
            getenv("RADV_FORCE_VRS_CONFIG_FILE") ? "_CONFIG_FILE" : "");
        unsetenv("RADV_FORCE_VRS_CONFIG_FILE");
        unsetenv("RADV_FORCE_VRS");
    }
#endif
    VkResult r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    if (r != VK_SUCCESS && validate) {
        LOG("[vk] validation layer unavailable (%d); continuing without\n", r);
        ci.enabledLayerCount = 0;
        ci.enabledExtensionCount--;
        validate = false;
        r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    }
    if (r != VK_SUCCESS) FATAL("vkCreateInstance: %d (no Vulkan driver answered)\n", r);
    if (validate || ar) {
        PFN_vkCreateDebugUtilsMessengerEXT f =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                               (ar ? VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT : 0),
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT |
                           (ar ? VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT : 0),
            .pfnUserCallback = debug_cb};
        if (f) f(g_vk.inst, &mi, NULL, &messenger);
    }
}

bool vk_api12(void) { return g_vk.api12; }  // (the C++ files: FSR 3 and frame generation stay off on a 1.2 driver)

static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

// A Vulkan 1.2 driver is taken when it has, as extensions, what the renderer uses of 1.3's core: dynamic rendering,
// synchronization2 and the extended dynamic state (both). The commands then go through their KHR / EXT names
// (vk13.h), the shaders are compiled to SPIR-V 1.5 (spirv.c), and the graphics pipeline libraries, FSR 3 and frame
// generation stay off. Each extension missing is logged, so a report from such a card says what its driver lacks.
// SAVAGEWIND_VK_API12=1: a 1.3 driver used that way (testing; with the validation layer, every use of 1.3's core is
// reported). =2: and taken as one without dynamic rendering, to see the error a card with such a driver gets.
// `why` gets what the driver lacks, for the error when no GPU is usable (pick_device).
static void why_add(char *why, size_t cap, const char *fmt, ...) {
    size_t l = strlen(why);
    if (l + 1 >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why + l, cap - l, fmt, ap);
    va_end(ap);
}
static const char *const k_api12_ext[] = {VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
                                          VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME,
                                          VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME};
static bool api12_usable(VkPhysicalDevice pd, uint32_t index, char *why, size_t cap) {
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
    if (!ep) return false;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ep);
    bool ok = true;
    for (size_t i = 0; i < sizeof k_api12_ext / sizeof *k_api12_ext; i++)
        if (!has_ext(ep, ne, k_api12_ext[i]) || (api12_forced() == 2 && !i)) {
            LOG("[vk] gpu %u: a Vulkan 1.2 driver without %s\n", index, k_api12_ext[i]);
            why_add(why, cap, "%s%s", ok ? "" : ", ", k_api12_ext[i]);
            ok = false;
        }
    free(ep);
    return ok;
}

Vk13 g_vk13;
static void vk13_load(void) {
    bool k = g_vk.api12;
#define FN(field, core, old) \
    g_vk13.field = (PFN_vk##core)vkGetDeviceProcAddr(g_vk.dev, k ? "vk" #old : "vk" #core); \
    if (!g_vk13.field) FATAL("the Vulkan driver has no %s\n", k ? "vk" #old : "vk" #core);
    FN(QueueSubmit2, QueueSubmit2, QueueSubmit2KHR)
    FN(CmdBeginRendering, CmdBeginRendering, CmdBeginRenderingKHR)
    FN(CmdEndRendering, CmdEndRendering, CmdEndRenderingKHR)
    FN(CmdPipelineBarrier2, CmdPipelineBarrier2, CmdPipelineBarrier2KHR)
    FN(CmdWriteTimestamp2, CmdWriteTimestamp2, CmdWriteTimestamp2KHR)
    FN(CmdSetCullMode, CmdSetCullMode, CmdSetCullModeEXT)
    FN(CmdSetFrontFace, CmdSetFrontFace, CmdSetFrontFaceEXT)
    FN(CmdSetPrimitiveTopology, CmdSetPrimitiveTopology, CmdSetPrimitiveTopologyEXT)
    FN(CmdSetDepthTestEnable, CmdSetDepthTestEnable, CmdSetDepthTestEnableEXT)
    FN(CmdSetDepthWriteEnable, CmdSetDepthWriteEnable, CmdSetDepthWriteEnableEXT)
    FN(CmdSetDepthCompareOp, CmdSetDepthCompareOp, CmdSetDepthCompareOpEXT)
    FN(CmdSetStencilTestEnable, CmdSetStencilTestEnable, CmdSetStencilTestEnableEXT)
    FN(CmdSetStencilOp, CmdSetStencilOp, CmdSetStencilOpEXT)
    FN(CmdSetDepthBiasEnable, CmdSetDepthBiasEnable, CmdSetDepthBiasEnableEXT)
    FN(CmdSetPrimitiveRestartEnable, CmdSetPrimitiveRestartEnable, CmdSetPrimitiveRestartEnableEXT)
#undef FN
}

#ifdef _WIN32
// Windows' graphics adapters and the Vulkan device each one is (gpu_select.h): a card Windows has and no Vulkan driver
// offered is named, with where a hybrid laptop picks the GPU for a program; a card missing from both is switched off.
static void log_windows_adapters(VkPhysicalDevice *pd, uint32_t n) {
    uint64_t luid[16] = {0};
    char names[16][VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    const char *name[16];
    int nvk = n < 16 ? (int)n : 16;
    for (int i = 0; i < nvk; i++) {
        VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
        vkGetPhysicalDeviceProperties(pd[i], &p2.properties);
        if (p2.properties.apiVersion >= VK_API_VERSION_1_1) {
            vkGetPhysicalDeviceProperties2(pd[i], &p2);
            if (id.deviceLUIDValid) memcpy(&luid[i], id.deviceLUID, sizeof luid[i]);
        }
        snprintf(names[i], sizeof names[i], "%s", p2.properties.deviceName);
        name[i] = names[i];
    }
    PlatGpuAdapter a[16];
    int na = plat_gpu_adapters(a, 16);
    for (int i = 0; i < na; i++) {
        int k = gpu_adapter_vulkan(a[i].vendor, a[i].luid, a[i].name, nvk, luid, name);
        char where[32];
        snprintf(where, sizeof where, "Vulkan gpu %d", k);
        LOG("[vk] Windows adapter %d: %s (vendor %#06x, %llu MB of its own): %s\n", i, a[i].name, a[i].vendor,
            (unsigned long long)a[i].vram_mb, k >= 0 ? where : k == -1 ? "no Vulkan device" : "not a Vulkan one");
        if (gpu_adapter_hidden(k, a[i].vram_mb))
            LOG("[vk] %s: Windows has it but no Vulkan driver offered it to Savage Wind. A hybrid laptop's driver hides "
                "it from a program it runs on the integrated GPU: High performance for savagewind.exe in Windows "
                "Settings > System > Display > Graphics and in the card's control panel (NVIDIA: Manage 3D settings > "
                "Program settings). Otherwise its driver's install is damaged\n", a[i].name);
    }
    char pref[160];
    if (plat_gpu_preference(pref, sizeof pref)) LOG("[vk] Windows' graphics preference for savagewind.exe: %s\n", pref);
}

// A graphics card with memory of its own in a PC that can't share the game's whole heap with it: what the GPU uses of
// the heap is kept in video memory, and the heap isn't imported (exec_memory.c gmem_mirror_alloc, #1697). By what
// Windows grants this process now (VK_EXT_memory_budget): the heap (3120 MB) and HEAP_MIRROR_SPARE_MB must fit in the
// shared memory, half of the PC's, or it is kept apart; under HEAP_MIRROR_VRAM_MB of video memory there is no room for
// that, and the heap is imported as before. SAVAGEWIND_VK_HEAP_MIRROR=0 / 1: never / whatever the memory.
// The sparse heap (Intel's integrated GPUs with little shared memory) is always kept so: it imported piece by piece all
// through play, and on Windows an import loses what the game writes to the first byte of a page at that moment (shown
// on an RTX 3060: 2000 imports of 2 MB with a thread filling them, 1094 left such a byte as it was). A -1 of a table the
// game was filling read -256 then, and the game crashed as it loaded the paths of the next area (#1405, #1644).
#define HEAP_MIRROR_SPARE_MB 512
#define HEAP_MIRROR_VRAM_MB 3072
// (shared, the card's own: the largest heap of each, and what Windows grants of it)
static void heap_grants(const VkPhysicalDeviceMemoryProperties *mp, uint64_t size[2], uint64_t budget[2]) {
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
    if (ep) vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep);
    bool ext = ep && has_ext(ep, ne, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    free(ep);
    VkPhysicalDeviceMemoryBudgetPropertiesEXT bud = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 mp2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &bud};
    if (ext) vkGetPhysicalDeviceMemoryProperties2(g_vk.phys, &mp2);
    for (uint32_t i = 0; i < mp->memoryHeapCount; i++) {
        int own = (mp->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
        if (mp->memoryHeaps[i].size <= size[own]) continue;
        size[own] = mp->memoryHeaps[i].size;
        budget[own] = ext && bud.heapBudget[i] ? bud.heapBudget[i] : size[own] / 100 * 85;
    }
    const char *es = getenv("SAVAGEWIND_SHARED_BUDGET_MB");  // (tests: a PC with less)
    if (es && atoll(es) > 0) budget[0] = (uint64_t)atoll(es) << 20;
    budget[1] = vram_budget_cap(budget[1]);
}
static void heap_mirror_pick(const VkPhysicalDeviceMemoryProperties *mp) {
    const char *e = getenv("SAVAGEWIND_VK_HEAP_MIRROR");
    uint64_t size[2] = {0}, budget[2] = {0};
    heap_grants(mp, size, budget);
    uint64_t heap = rt_game_heap_size();
    bool tight = g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && budget[0] &&
                 budget[0] < heap + ((uint64_t)HEAP_MIRROR_SPARE_MB << 20);
    bool room = budget[1] >= (uint64_t)HEAP_MIRROR_VRAM_MB << 20;
    bool sparse = plat_guest_sparse_heap_enabled();
    g_vk.heap_mirror = e ? atoi(e) != 0 : sparse || (tight && room);
    LOG("[vk] the game's heap (%llu MB): %s; Windows grants %llu of %llu MB of shared memory, %llu of %llu MB of video memory\n",
        (unsigned long long)(heap >> 20),
        g_vk.heap_mirror ? "what the GPU uses of it copied" : sparse ? "what the GPU uses of it imported"
                         : tight ? "imported whole, short of video memory" : "imported",
        (unsigned long long)(budget[0] >> 20), (unsigned long long)(size[0] >> 20), (unsigned long long)(budget[1] >> 20),
        (unsigned long long)(size[1] >> 20));
}
#endif

#ifdef _WIN32
// (heap_marker.h) cache/heap_marker.txt: a device lost while Automatic had "Use less RAM" on
static bool heap_on_trial;  // Automatic picked it, and could have done without
void vk_cache_path(char *out, size_t n, const char *name);
static bool heap_marker_read(char *path, size_t n, HeapMarker *m) {
    vk_cache_path(path, n, "heap_marker.txt");
    char s[128] = "";
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t got = fread(s, 1, sizeof s - 1, f);
    fclose(f);
    s[got] = 0;
    if (heap_marker_parse(s, m)) return true;
    *m = (HeapMarker){0};
    return false;
}
static void heap_marker_write(const char *path, const HeapMarker *m) {
    char s[128];
    heap_marker_print(s, sizeof s, m);
    FILE *f = fopen(path, "wb");
    if (!f || fputs(s, f) < 0) LOG("[vk] could not write %s\n", path);
    if (f) fclose(f);
}
static bool heap_marker_whole(void) {  // this start: the whole heap, for a device lost before
    char path[1200];
    HeapMarker m = {0};
    if (!heap_marker_read(path, sizeof path, &m)) return false;
    if (!heap_marker_same(&m, g_vk.props.vendorID, g_vk.props.deviceID, g_vk.props.driverVersion)) {
        LOG("[vk] sparse heap auto: another driver or GPU since the device was lost with it, tried again\n");
        remove(path);
        return false;
    }
    if (!heap_marker_start(&m, g_vk.props.vendorID, g_vk.props.deviceID, g_vk.props.driverVersion)) return false;
    LOG("[vk] sparse heap auto: the GPU was lost with it (%u times): the whole heap imported, for this start and %u more\n",
        m.losses, m.starts);
    heap_marker_write(path, &m);
    return true;
}
static void heap_marker_note_lost(void) {
    char path[1200];
    HeapMarker m = {0};
    (void)heap_marker_read(path, sizeof path, &m);
    heap_marker_lost(&m, g_vk.props.vendorID, g_vk.props.deviceID, g_vk.props.driverVersion);
    heap_marker_write(path, &m);
    LOG("[vk] sparse heap auto: left out of the next %u starts\n", m.starts);
}
#endif

// Discrete GPU first (SAVAGEWIND_GPU=<index> picks one), needs Vulkan 1.3 (or 1.2 with the extensions above) and a
// queue that can present.
static void pick_device(void) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_vk.inst, &n, NULL);
    VkPhysicalDevice *pd = calloc(n ? n : 1, sizeof *pd);
    if (n) vkEnumeratePhysicalDevices(g_vk.inst, &n, pd);
#ifdef _WIN32
    log_windows_adapters(pd, n);
#endif
    if (!n) FATAL("no Vulkan device\n");
    const char *override = getenv("SAVAGEWIND_GPU");
    int want = override && *override ? gpu_index_parse(override) : g_settings.gpu;
    if (override && *override && want < 0 && strcmp(override, "auto"))
        LOG("[vk] invalid SAVAGEWIND_GPU '%s'; using automatic selection\n", override);
    int best = -1, best_score = -1;
    char why[600] = "";  // (each GPU turned down and the reason: the error's text when none is usable)
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        LOG("[vk] gpu %u: %s (api %u.%u.%u)\n", i, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
            VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        if (p.apiVersion < VK_API_VERSION_1_2) {
            why_add(why, sizeof why, " %s: its driver has Vulkan %u.%u, older than 1.2.", p.deviceName,
                    VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion));
            continue;
        }
        if (p.apiVersion < VK_API_VERSION_1_3 || api12_forced()) {
            char lacks[300] = "";
            if (!api12_usable(pd[i], i, lacks, sizeof lacks)) {
                why_add(why, sizeof why, " %s: its driver has Vulkan 1.2 without %s.", p.deviceName, lacks);
                continue;
            }
        }
        // Check presentation before scoring: a headless adapter must not hide a usable GPU.
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd[i], &nq, NULL);
        VkQueueFamilyProperties *qp = calloc(nq ? nq : 1, sizeof *qp);
        if (!qp) FATAL("cannot allocate GPU queue properties\n");
        vkGetPhysicalDeviceQueueFamilyProperties(pd[i], &nq, qp);
        bool usable = false;
        for (uint32_t q = 0; q < nq; q++) {
            VkBool32 present = VK_FALSE;
            if (vkGetPhysicalDeviceSurfaceSupportKHR(pd[i], q, g_vk.surface, &present) == VK_SUCCESS &&
                present && qp[q].queueCount && (qp[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
                (qp[q].queueFlags & VK_QUEUE_COMPUTE_BIT)) usable = true;
        }
        free(qp);
        if (!usable) {
            why_add(why, sizeof why, " %s: it cannot draw to this window.", p.deviceName);
            continue;
        }
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if ((int)i == want) score = 100;
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0) FATAL("no usable GPU.%s\n", why);  // (the platform's error box explains what is needed)
    if (want >= 0 && best != want)
        LOG("[vk] requested GPU %d unavailable or unsuitable; falling back to GPU %d\n", want, best);
    LOG("[vk] selected GPU %d (%s)\n", best, best == want ? "requested" : "automatic");
    g_vk.phys = pd[best];
    free(pd);
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    g_vk.api12 = g_vk.props.apiVersion < VK_API_VERSION_1_3 || api12_forced();
    if (g_vk.api12)
        LOG("[vk] a Vulkan 1.2 driver%s: 1.3's commands through their extensions, SPIR-V 1.5, no pipeline libraries, "
            "no FSR 3\n", api12_forced() ? " (SAVAGEWIND_VK_API12)" : "");
    g_vk.is_mali = g_vk.props.vendorID == 0x13B5;  // (Arm)
#ifdef _WIN32
    {   // sparse_heap = auto: an AMD integrated GPU short of shared memory (below), or an Intel integrated GPU whose shared memory can't hold the whole guest heap
        // (3120 MB) and the game's textures. It was on for every Intel integrated GPU, and those with memory to spare crashed in
        // the game code a few minutes in (#596 UHD 620 with 16 GB, #619 Iris Xe, #695 Arc 130T with 8972 MB), fixed
        // there by sparse_heap = off; the sparse heap was made for the ones that run out of shared memory (#197).
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
        uint64_t local = 0;
        for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
            if ((mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[i].size > local)
                local = mp.memoryHeaps[i].size;
        bool intel_igpu =
            g_vk.props.vendorID == 0x8086 && g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        bool small = local < (6ull << 30);
        if (intel_igpu)
            LOG("[vk] sparse heap auto: shared memory %llu MB, %s\n", (unsigned long long)(local >> 20),
                small ? "under 6144 MB: the sparse heap" : "6144 MB or more: the whole heap imported");
        bool pick = intel_igpu && small;
        // AMD's integrated GPUs that Windows grants less shared memory than the game's memory needs (heap_marker.h
        // heap_amd_picks). The whole heap works there too: one lost device, and the next starts go back to it. Not the
        // Intel ones above: the whole heap doesn't fit there. Tests: SAVAGEWIND_TEST_SPARSE_AUTO=1, as if Automatic picked
        // it for this GPU; =2, as if this GPU were an AMD integrated one (with SAVAGEWIND_SHARED_BUDGET_MB).
        const char *test = getenv("SAVAGEWIND_TEST_SPARSE_AUTO");
        bool amd = (g_vk.props.vendorID == 0x1002 && g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) ||
                   (test && atoi(test) == 2);
        if ((amd || test) && g_settings.sparse_heap == SPARSE_HEAP_AUTO && !getenv("SAVAGEWIND_VK_SPARSE_HEAP")) {
            uint64_t size[2] = {0}, grant[2] = {0}, heap = rt_game_heap_size();
            heap_grants(&mp, size, grant);
            bool want = amd ? heap < GAME_HEAP_CONSOLE + GAME_HEAP_LEAST_MORE &&  // (never tried with more game memory)
                              heap_amd_picks(heap >> 20, grant[0] >> 20, grant[1] >> 20) : true;
            if (want) pick = heap_on_trial = !heap_marker_whole();
            LOG("[vk] \"Use less RAM\" (sparse_heap = auto): %s; Windows grants this integrated GPU %llu MB of shared memory "
                "and %llu MB of its own, the game's memory takes %llu MB\n",
                pick ? "turned on by itself" : want ? "not this time, after a lost graphics device" : "not needed or no room, off",
                (unsigned long long)(grant[0] >> 20), (unsigned long long)(grant[1] >> 20), (unsigned long long)(heap >> 20));
        }
        plat_guest_sparse_heap_configure(pick);
        {   // (before anything here uses the game's memory's size)
            VkPhysicalDeviceMaintenance3Properties m3 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES};
            VkPhysicalDeviceDriverProperties drv = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, .pNext = &m3};
            VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drv};
            vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
            kernel_memory_card(&(GameMemoryCard){.nvidia = drv.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY,
                                                 .sparse = plat_guest_sparse_heap_enabled(), .vram_mb = local >> 20,
                                                 .alloc_max = m3.maxMemoryAllocationSize});
        }
        heap_mirror_pick(&mp);
    }
#endif
    { extern void vk_translator_setup(void); vk_translator_setup(); }
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    g_vk.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &present);
        LOG("[vk] queue family %u: flags %#x, queues %u, present %s, sparse binding %s\n", i, qp[i].queueFlags,
            qp[i].queueCount, present ? "yes" : "no",
            (qp[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) ? "yes" : "no");
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && present) {
            g_vk.qfam = i;
            g_vk.qfam_count = qp[i].queueCount;
            g_vk.sparse_queue = (qp[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0;
            break;
        }
    }
    free(qp);
    if (g_vk.qfam == UINT32_MAX) FATAL("no graphics+present queue\n");
    LOG("[vk] using %s\n", g_vk.props.deviceName);
    // Colour images with a list of their view formats (textures.c create_image), on integrated GPUs by default: there
    // the memory traffic it saves pays (Radeon 660M; LAS Recomp 03ee802f measured an Intel UHD 770 faster and an
    // RTX 3080 Ti slightly slower). =2: lists only for the colour targets the game marks compressible
    // (NVN_TEXTURE_FLAGS_COMPRESSIBLE, what Maxwell compresses); uploaded, decoded and aliased textures keep none. The
    // default on Linux AMD (RADV: the Steam Deck), where lists on every colour target showed small purple specks
    // flickering on the ground (Great Plateau, user play test 2026-10-29): Steam Deck 2026-11-23, 4 starts each, castle
    // about +0.5% fps, Kakariko +0.1-1.8%; Plateau speck count 40 against 55 with lists off (no DCC specks).
    // SAVAGEWIND_VK_LEAN_USAGE=0 / =1 / =2 overrides (0: no lists, as Linux AMD had before).
    const char *lean = getenv("SAVAGEWIND_VK_LEAN_USAGE");
    int lean_default = g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
#ifdef __linux__
    if (g_vk.props.vendorID == 0x1002) lean_default = 2;
#endif
#ifdef _WIN32
    // Intel's last Windows drivers for its older integrated GPUs (API 1.3.215: UHD 620, UHD 10th gen) read 0x298 in
    // vkCmdBeginRendering at a 192x192 R16 terrain target (#596, #622). Off there as a likely cause: it was not (the
    // crash came without them too; dummy_depth.h has the cause, #1554), left as it was, not measured there.
    if (g_vk.props.vendorID == 0x8086 && lean_default && g_vk.props.apiVersion <= VK_MAKE_API_VERSION(0, 1, 3, 215))
        lean_default = 0;
#endif
    int lean_v = lean && *lean ? atoi(lean) : lean_default;
    g_vk.lean_usage = lean_v == 2 ? 2 : lean_v != 0;
    LOG("[vk] view format lists %s\n", g_vk.lean_usage == 2 ? "on for compressible targets" : g_vk.lean_usage ? "on" : "off");
    perfmon_set_gpu_hint(g_vk.props.deviceName);
#ifdef __linux__
    // DRM numbering is independent of Vulkan's enumeration: card0 can be the iGPU while the dGPU renders.
    uint32_t ne = 0;
    if (vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL) == VK_SUCCESS && ne) {
        VkExtensionProperties *ep = calloc(ne, sizeof *ep);
        if (ep && vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep) == VK_SUCCESS &&
            has_ext(ep, ne, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) {
            VkPhysicalDeviceDrmPropertiesEXT drm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drm};
            vkGetPhysicalDeviceProperties2(g_vk.phys, &props);
            if (drm.hasRender) perfmon_set_gpu_drm((int)drm.renderMajor, (int)drm.renderMinor);
            else if (drm.hasPrimary) perfmon_set_gpu_drm((int)drm.primaryMajor, (int)drm.primaryMinor);
        }
        free(ep);
    }
#endif
}

static void sparse_host_import_probe(void) {
    if (!g_vk.sparse_buffer || !g_vk.sparse_queue || !g_vk.host_import) {
        LOG("[vk] sparse host-import binding probe: unavailable (requires sparse buffer, sparse queue, and external host memory)\n");
        return;
    }

    VkPhysicalDeviceExternalBufferInfo ext_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
        .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkExternalBufferProperties ext_props = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    vkGetPhysicalDeviceExternalBufferProperties(g_vk.phys, &ext_info, &ext_props);
    if (!(ext_props.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) {
        LOG("[vk] sparse host-import binding probe: sparse storage buffers cannot import host memory on this driver\n");
        return;
    }

    VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external,
        .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT,
        .size = 16 * 1024 * 1024,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    VkBuffer buffer = VK_NULL_HANDLE;
    VkResult r = vkCreateBuffer(g_vk.dev, &buffer_info, NULL, &buffer);
    if (r != VK_SUCCESS) {
        LOG("[vk] sparse host-import binding probe: sparse buffer creation failed (%d)\n", r);
        return;
    }

    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk.dev, buffer, &req);
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &host_props};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &props);
    VkDeviceSize block_size = req.alignment;
    VkDeviceSize pointer_alignment = host_props.minImportedHostPointerAlignment;
    if (!block_size || block_size > SIZE_MAX || !pointer_alignment || pointer_alignment > SIZE_MAX) {
        LOG("[vk] sparse host-import binding probe: invalid block/alignment (%llu/%llu)\n",
            (unsigned long long)block_size, (unsigned long long)pointer_alignment);
        vkDestroyBuffer(g_vk.dev, buffer, NULL);
        return;
    }
    size_t alignment = (size_t)(block_size > pointer_alignment ? block_size : pointer_alignment);
    size_t allocation_size = (size_t)block_size;
#ifdef _WIN32
    void *host = _aligned_malloc(allocation_size, alignment);
#else
    void *host = NULL;
    if (posix_memalign(&host, alignment, allocation_size) != 0) host = NULL;
#endif
    if (!host) {
        LOG("[vk] sparse host-import binding probe: aligned host allocation failed (%llu bytes)\n",
            (unsigned long long)block_size);
        vkDestroyBuffer(g_vk.dev, buffer, NULL);
        return;
    }
    memset(host, 0, allocation_size);

    PFN_vkGetMemoryHostPointerPropertiesEXT get_host_props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT host_memory = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!get_host_props || get_host_props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host,
                                          &host_memory) != VK_SUCCESS) {
        LOG("[vk] sparse host-import binding probe: host pointer memory-type query failed\n");
        goto cleanup;
    }
    VkPhysicalDeviceMemoryProperties memory_props;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &memory_props);
    uint32_t memory_type = UINT32_MAX;
    uint32_t compatible = req.memoryTypeBits & host_memory.memoryTypeBits;
    for (uint32_t i = 0; i < memory_props.memoryTypeCount; i++) {
        if (compatible & (1u << i)) {
            memory_type = i;
            break;
        }
    }
    if (memory_type == UINT32_MAX) {
        LOG("[vk] sparse host-import binding probe: no compatible memory type (buffer %#x, host %#x)\n",
            req.memoryTypeBits, host_memory.memoryTypeBits);
        goto cleanup;
    }

    VkImportMemoryHostPointerInfoEXT import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = host};
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                  .pNext = &import,
                                  .allocationSize = block_size,
                                  .memoryTypeIndex = memory_type};
    VkDeviceMemory memory = VK_NULL_HANDLE;
    r = vkAllocateMemory(g_vk.dev, &alloc, NULL, &memory);
    if (r != VK_SUCCESS) {
        LOG("[vk] sparse host-import binding probe: imported memory allocation failed (%d)\n", r);
        goto cleanup;
    }

    VkSparseMemoryBind bind = {.resourceOffset = 0, .size = block_size, .memory = memory, .memoryOffset = 0};
    VkSparseBufferMemoryBindInfo buffer_bind = {.buffer = buffer, .bindCount = 1, .pBinds = &bind};
    VkBindSparseInfo bind_info = {.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
                                  .bufferBindCount = 1,
                                  .pBufferBinds = &buffer_bind};
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    bool bind_submitted = false;
    r = vkCreateFence(g_vk.dev, &fence_info, NULL, &fence);
    if (r == VK_SUCCESS) {
        r = vkQueueBindSparse(g_vk.queue, 1, &bind_info, fence);
        bind_submitted = r == VK_SUCCESS;
    }
    if (r == VK_SUCCESS) r = vkWaitForFences(g_vk.dev, 1, &fence, VK_TRUE, UINT64_MAX);
    if (bind_submitted && r != VK_SUCCESS) vkQueueWaitIdle(g_vk.queue);
    if (fence) vkDestroyFence(g_vk.dev, fence, NULL);
    if (r == VK_SUCCESS) {
        g_vk.sparse_host_import = true;
        LOG("[vk] sparse host-import binding probe: PASS (block %llu bytes, memory type %u)\n",
            (unsigned long long)block_size, memory_type);
    } else {
        LOG("[vk] sparse host-import binding probe: bind/wait failed (%d)\n", r);
    }
    vkDestroyBuffer(g_vk.dev, buffer, NULL);
    vkFreeMemory(g_vk.dev, memory, NULL);
    buffer = VK_NULL_HANDLE;
cleanup:
#ifdef _WIN32
    _aligned_free(host);
#else
    free(host);
#endif
    if (buffer) vkDestroyBuffer(g_vk.dev, buffer, NULL);
}

// The graphics card the game draws with (Savage Wind Configuration's shader precompilation box: which GPU builds them,
// on a laptop with two, #1502); NULL before the device is chosen
const char *renderer_gpu_name(void) { return g_vk.phys && g_vk.props.deviceName[0] ? g_vk.props.deviceName : NULL; }

// Video > Upscaler: NVIDIA DLSS needs an NVIDIA RTX GPU (tensor cores: GeForce / Quadro RTX, the RTX A / Ada
// workstation cards; not the GTX 16 series)
bool renderer_gpu_rtx(void) {
    return g_vk.phys && g_vk.props.vendorID == 0x10DE && strstr(g_vk.props.deviceName, "RTX") != NULL;
}

static bool g_fault_ext;
// After VK_ERROR_DEVICE_LOST: what the driver says faulted (VK_EXT_device_fault), into the log.
void vk_device_fault_report(void) {
    static int once;
    if (once++) return;
#ifdef _WIN32
    if (heap_on_trial && plat_guest_sparse_heap_enabled()) heap_marker_note_lost();
#endif
    extern void vk_checkpoints_report(void);
    vk_checkpoints_report();
    if (!g_fault_ext) return;
    PFN_vkGetDeviceFaultInfoEXT get = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetDeviceFaultInfoEXT");
    if (!get) return;
    VkDeviceFaultCountsEXT c = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (get(g_vk.dev, &c, NULL) != VK_SUCCESS) { LOG("[vk] device fault: no info\n"); return; }
    VkDeviceFaultAddressInfoEXT addr[16];
    VkDeviceFaultVendorInfoEXT vend[16];
    if (c.addressInfoCount > 16) c.addressInfoCount = 16;
    if (c.vendorInfoCount > 16) c.vendorInfoCount = 16;
    c.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addr, .pVendorInfos = vend};
    if (get(g_vk.dev, &c, &info) != VK_SUCCESS && 0) return;
    LOG("[vk] device fault: %s\n", info.description);
    static const char *const kind[] = {"none", "read invalid", "write invalid", "execute invalid", "ip unknown", "ip invalid", "ip valid"};
    for (uint32_t i = 0; i < c.addressInfoCount; i++)
        LOG("[vk]   address %s %#llx (precision %#llx)\n", addr[i].addressType < 7 ? kind[addr[i].addressType] : "?",
            (unsigned long long)addr[i].reportedAddress, (unsigned long long)addr[i].addressPrecision);
    extern void rtr_name_address(uint64_t a);
    for (uint32_t i = 0; i < c.addressInfoCount; i++)
        if (addr[i].addressType == VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT ||
            addr[i].addressType == VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT)
            rtr_name_address(addr[i].reportedAddress);
    for (uint32_t i = 0; i < c.vendorInfoCount; i++)
        LOG("[vk]   vendor: %s (code %#llx data %#llx)\n", vend[i].description, (unsigned long long)vend[i].vendorFaultCode,
            (unsigned long long)vend[i].vendorFaultData);
}

static void pipeline_cache_load(void);
static void *pc_saver(void *arg);

// RADV on a GCN chip (before RDNA): its name ends with the chip, "AMD Radeon RX 560 Series (RADV POLARIS11)"
static bool radv_gcn(void) {
    static const char *const gcn[] = {"TAHITI", "PITCAIRN", "VERDE", "OLAND", "HAINAN", "BONAIRE", "KAVERI", "KABINI",
                                      "MULLINS", "HAWAII", "TONGA", "ICELAND", "CARRIZO", "FIJI", "STONEY", "POLARIS",
                                      "VEGAM", "VEGA", "RAVEN", "RENOIR", "GFX8", "GFX9"};
    const char *r = strstr(g_vk.props.deviceName, "(RADV ");
    if (!r) return false;
    for (size_t i = 0; i < sizeof gcn / sizeof *gcn; i++)
        if (!strncmp(r + 6, gcn[i], strlen(gcn[i]))) return true;
    return false;
}

// RADV on a Vega chip (GCN 5: Raven, Renoir, Vega 10 / 20, not Vega M, which is Polaris based)
static bool radv_vega(void) {
    const char *r = strstr(g_vk.props.deviceName, "(RADV ");
    if (!r) return false;
    r += 6;
    return !strncmp(r, "RAVEN", 5) || !strncmp(r, "RENOIR", 6) || !strncmp(r, "GFX9", 4) ||
           (!strncmp(r, "VEGA", 4) && strncmp(r, "VEGAM", 5));
}

// RADV from a Mesa before 26.2 (its driverVersion is Mesa's own major.minor.patch). A development snapshot does not
// report the version it is named after: Mesa counts "26.2.0-devel" down to 26.1.99 (vk_get_driver_version), which is
// what SteamOS 3.9 ships (Mesa 26.2.0-devel, git-5c65d4fc31, on the Steam Deck). That one draws right with pipeline
// libraries (Kakariko, Goron City) and links a new pipeline in 7.6 ms where a whole one took 30-95 ms, so 26.1.99
// counts as 26.2. An earlier snapshot of the same name could still be before the fix: SAVAGEWIND_VK_NO_GPL=1 there.
static bool radv_before_mesa_26_2(void) {
    if (!strstr(g_vk.props.deviceName, "(RADV ")) return false;
    uint32_t v = g_vk.props.driverVersion, major = VK_VERSION_MAJOR(v), minor = VK_VERSION_MINOR(v);
    if (major == 26 && minor == 1 && VK_VERSION_PATCH(v) >= 99) return false;
    return major < 26 || (major == 26 && minor < 2);
}

// RADV on an RDNA 4 chip (RX 9060 / 9070): "AMD Radeon RX 9070 XT (RADV GFX1201)"
static bool radv_gfx12(void) { return strstr(g_vk.props.deviceName, "(RADV GFX12") != NULL; }
bool vk_shader_fp16(void) { return g_vk.fp16; }
static bool pipeline_robustness;
bool vk_pipeline_robustness(void) { return pipeline_robustness; }  // (VK_EXT_pipeline_robustness on: fsr_api.cpp)

// Intel XeSS's chain of the device features it wants (theirs, or NULL) joined to the game's (ours: a feature structure at
// least). A chain holds one structure of a kind, and XeSS's has the Vulkan 1.0, 1.2 and 1.3 ones, as the game's: with both
// in it, it was up to the driver which set counted (the validation layer reports it). Theirs go into ours, the features the
// device has (have); a structure ours lacks goes to its end.
static void add_features(VkBaseOutStructure *ours, VkBaseOutStructure *theirs, const VkBaseOutStructure *have) {
    for (VkBaseOutStructure *next; theirs; theirs = next) {
        next = theirs->pNext;
        VkStructureType t = theirs->sType;
        VkBaseOutStructure *o = ours;
        while (o->sType != t && o->pNext) o = o->pNext;
        if (o->sType != t) {
            o->pNext = theirs;
            theirs->pNext = NULL;
            continue;
        }
        const VkBaseOutStructure *h = have;
        while (h && h->sType != t) h = h->pNext;
        size_t n = t == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2            ? sizeof(VkPhysicalDeviceFeatures2)
                   : t == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES ? sizeof(VkPhysicalDeviceVulkan11Features)
                   : t == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES ? sizeof(VkPhysicalDeviceVulkan12Features)
                   : t == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES ? sizeof(VkPhysicalDeviceVulkan13Features)
                                                                                : 0;
        for (size_t i = sizeof *o / sizeof(VkBool32); i < n / sizeof(VkBool32); i++)
            if (((VkBool32 *)theirs)[i] && h && ((const VkBool32 *)h)[i]) ((VkBool32 *)o)[i] = VK_TRUE;
    }
}

#ifdef __linux__
static void vk_exit_first(void);  // (exit_save_locked's comment)
#endif

static void create_device(void) {
#ifdef _WIN32
    VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &props);
    perfmon_set_gpu_luid(id.deviceLUIDValid ? id.deviceLUID : NULL,
                         g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
#endif
    uint32_t ne = 0;
    static const char *const sparse_heap_modes[SPARSE_HEAP_COUNT] = {"auto", "on", "off"};
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep);
    // Intel XeSS (vulkan/xess.h): its own device extensions (VK_EXT_mutable_descriptor_type, most often) and its
    // feature chain, asked of the library so its version decides (its features are appended to the device's chain)
    const char *const *xess_ext = NULL;
    uint32_t n_xess_ext = 0;
    void *xess_features = NULL;
    bool xess_dev_reqs = xess_required_device_extensions(g_vk.inst, g_vk.phys, &xess_ext, &n_xess_ext, &xess_features);
    VkPhysicalDeviceFeatures2 sparse_features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &sparse_features);
    LOG("[vk] sparse buffer capability: sparseBinding %s, sparseResidencyBuffer %s, address space %llu MB\n",
        sparse_features.features.sparseBinding ? "yes" : "no",
        sparse_features.features.sparseResidencyBuffer ? "yes" : "no",
        (unsigned long long)(g_vk.props.limits.sparseAddressSpaceSize >> 20));
#ifdef VK_EXT_external_memory_host
    if (has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) {
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &host_props};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &props);
        LOG("[vk] external host memory import: supported, minimum pointer alignment %llu bytes\n",
            (unsigned long long)host_props.minImportedHostPointerAlignment);
    } else {
        LOG("[vk] external host memory import: not supported\n");
    }
#endif
    {
        VkPhysicalDeviceMemoryProperties memory;
        vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &memory);
        uint64_t local = 0, all = 0;
        for (uint32_t i = 0; i < memory.memoryHeapCount; i++) {
            if ((memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && memory.memoryHeaps[i].size > local)
                local = memory.memoryHeaps[i].size;
            all += memory.memoryHeaps[i].size;
            LOG("[vk] memory heap %u: %llu MB, flags %#x\n", i,
                (unsigned long long)(memory.memoryHeaps[i].size >> 20), memory.memoryHeaps[i].flags);
        }
        // (An integrated GPU's use counts the shared memory too, perfmon.c: its total is every heap, or the use went past
        // the few hundred MB an AMD one has of its own.)
        perfmon_set_vram_total((g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? all : local) >> 20);
        for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
            LOG("[vk] memory type %u: heap %u, flags %#x\n", i,
                memory.memoryTypes[i].heapIndex, memory.memoryTypes[i].propertyFlags);
        }
    }
    const char *ext[64];
    uint32_t n_ext = 0;
    ext[n_ext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    // (XeSS's device extensions: only where the library asked for them, and only those the driver has)
    for (uint32_t i = 0; xess_dev_reqs && i < n_xess_ext && n_ext < sizeof ext / sizeof ext[0]; i++)
        if (has_ext(ep, ne, xess_ext[i])) ext[n_ext++] = xess_ext[i];
    // (a portability driver - MoltenVK - must be asked for it when it lists it; its name is in vulkan_beta.h)
    if (has_ext(ep, ne, "VK_KHR_portability_subset") && n_ext < sizeof ext / sizeof ext[0]) ext[n_ext++] = "VK_KHR_portability_subset";

    const char *memory_priority_env = getenv("SAVAGEWIND_VK_MEMORY_PRIORITY");
    bool request_memory_priority = memory_priority_env && !strcmp(memory_priority_env, "1");

#ifdef VK_EXT_memory_budget
    g_vk.memory_budget =
        request_memory_priority &&
        has_ext(ep, ne, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);

    if (g_vk.memory_budget) {
        ext[n_ext++] = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
    }

    LOG("[vk] memory budget extension %s\n",
        !request_memory_priority ? "off" :
        g_vk.memory_budget ? "on" : "not supported");
#endif
#ifdef VK_EXT_memory_priority
    if (request_memory_priority && has_ext(ep, ne, VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME)) {
        VkPhysicalDeviceMemoryPriorityFeaturesEXT priority_have = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 priority_query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &priority_have};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &priority_query);
        g_vk.memory_priority = priority_have.memoryPriority;
        if (g_vk.memory_priority) ext[n_ext++] = VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME;
    }
    const char *memory_priority_status = g_vk.memory_priority ? "on" :
                                        request_memory_priority ? "not supported" :
                                                                  "off (set SAVAGEWIND_VK_MEMORY_PRIORITY=1 to enable)";
    LOG("[vk] memory priority %s\n", memory_priority_status);
#endif
#ifdef VK_EXT_pageable_device_local_memory
    if (plat_guest_sparse_heap_enabled() &&
            has_ext(ep, ne, VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME)) {
            VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT pageable_have = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT};
            VkPhysicalDeviceFeatures2 pageable_query = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                .pNext = &pageable_have};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &pageable_query);
            g_vk.pageable_device_local_memory = pageable_have.pageableDeviceLocalMemory;
            if (g_vk.pageable_device_local_memory) ext[n_ext++] = VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME;
        }
    LOG("[vk] pageable device-local memory %s\n",
        !plat_guest_sparse_heap_enabled() ? "off" :
        g_vk.pageable_device_local_memory ? "on" : "not supported");
#endif
    const char **ngx_ext = NULL;
    unsigned n_ngx_ext = 0;
    vk_dlss_required_device_extensions(&ngx_ext, &n_ngx_ext);
    for (unsigned i = 0; i < n_ngx_ext && n_ext < sizeof(ext) / sizeof(ext[0]); i++) {
        if (has_ext(ep, ne, ngx_ext[i])) ext[n_ext++] = ngx_ext[i];
        else LOG("[dlss] required device extension unavailable: %s\n", ngx_ext[i]);
    }
    bool ngx_bda = false;  // (DLSS Frame Generation: VK_KHR_buffer_device_address and its feature, bufferDeviceAddress)
    for (uint32_t i = 0; i < n_ext; i++) ngx_bda |= !strcmp(ext[i], VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
    bool addr_report = g_addr_report_hi && has_ext(ep, ne, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
    if (addr_report) ext[n_ext++] = VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME;
    if (g_addr_report_hi) LOG("[vk] address binding report %s\n", addr_report ? "on" : "not supported");
    const char *ck = getenv("SAVAGEWIND_VK_CHECKPOINTS");  // (=0: none)
    g_vk.nv_checkpoints = has_ext(ep, ne, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME) && !(ck && !strcmp(ck, "0"));
    if (g_vk.nv_checkpoints) {
        ext[n_ext++] = VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME;
        LOG("[vk] GPU checkpoints on (a device loss logs the pass the GPU was in; SAVAGEWIND_VK_CHECKPOINTS=0: off)\n");
    }
    g_vk.custom_border = has_ext(ep, ne, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (g_vk.custom_border) ext[n_ext++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    {   // NVN (as GL) takes a flat output from a primitive's last vertex, Vulkan from its first: flat-interpolated values
        // (material and instance indices, flat normals) came from the wrong vertex. VK_EXT_provoking_vertex's last-vertex
        // mode where the driver has it; SAVAGEWIND_VK_PROVOKING_LAST=0: Vulkan's first vertex, as before.
        const char *e = getenv("SAVAGEWIND_VK_PROVOKING_LAST");
        if (has_ext(ep, ne, VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME) && !(e && !strcmp(e, "0"))) {
            VkPhysicalDeviceProvokingVertexFeaturesEXT pv = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT};
            VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &pv};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
            g_vk.provoking_last = pv.provokingVertexLast;
        }
        if (g_vk.provoking_last) ext[n_ext++] = VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME;
        LOG("[vk] provoking vertex: %s\n", g_vk.provoking_last ? "last (as NVN)" : "first (no VK_EXT_provoking_vertex last mode)");
    }
    g_vk.calibrated = has_ext(ep, ne, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    if (g_vk.calibrated) ext[n_ext++] = VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
    g_vk.divisor = has_ext(ep, ne, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    if (g_vk.divisor) ext[n_ext++] = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
    g_vk.host_import = has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);  // guest heap as a GPU buffer (exec.c)
    if (g_vk.host_import) ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    bool mem_budget = has_ext(ep, ne, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);  // what the OS grants (vram.c, exec.c's heap copy)
    if (mem_budget) ext[n_ext++] = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
    g_vk.hdr_metadata = has_ext(ep, ne, VK_EXT_HDR_METADATA_EXTENSION_NAME);
    if (g_vk.hdr_metadata) ext[n_ext++] = VK_EXT_HDR_METADATA_EXTENSION_NAME;  // peak / game nits (device.c hdr_metadata_send)
#ifdef __linux__
    // the guest heap as GPU memory mapped at the heap's addresses (exec.c backend_heap_set)
    g_vk.dmabuf = has_ext(ep, ne, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) && has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    if (g_vk.dmabuf) {
        ext[n_ext++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
        ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
    }
#endif
    VkPhysicalDeviceDriverProperties drv = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    {
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drv};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
    }
#ifdef __linux__
    g_vk.radv = drv.driverID == VK_DRIVER_ID_MESA_RADV;
#endif
    g_vk.turnip = drv.driverID == VK_DRIVER_ID_MESA_TURNIP;
    g_vk.amd_proprietary = drv.driverID == VK_DRIVER_ID_AMD_PROPRIETARY;
    g_vk.moltenvk = drv.driverID == VK_DRIVER_ID_MOLTENVK;
    g_vk.nvidia = drv.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY;
#ifdef _WIN32
    g_fse_control = g_vk.amd_proprietary && g_surface_caps2 && has_ext(ep, ne, "VK_EXT_full_screen_exclusive");
    if (g_fse_control) ext[n_ext++] = "VK_EXT_full_screen_exclusive";
#endif
    // Intel's Windows driver (integrated GPUs, and Arc per Intel's KB 000103625) faults in vkGetPipelineCacheData
    // (igvk64.dll, reading 0x170) when another thread is making a pipeline with the same cache: the crashes in the
    // precompilation, the pre-warm and play of #1502, #1579 and #1587, whichever compile was in flight. Making them one
    // at a time, at most 4 at once or without pipeline libraries only ordered the makes among themselves: the cache's
    // copy kept overlapping them (0.7.1 also copied them every 20 s of setup, even with one thread making them:
    // setup ended there over and over). There every make, with a cache or not, ours or a library's (ImGui, FSR, XeSS),
    // goes through cache_gate shared and the copy alone (pc_write), as TotK PC recomp does (runtime/vk_pipeline.c,
    // MIT). SAVAGEWIND_VK_CACHE_LOCK=0 / 1 forces it.
    // SAVAGEWIND_VK_SERIAL_PIPELINES=N: at most N makes at once (1: one at a time, 0: no limit, the default).
    {
        const char *e = getenv("SAVAGEWIND_VK_CACHE_LOCK");
        g_vk.cache_lock = e && *e ? atoi(e) != 0 : drv.driverID == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
        if (g_vk.cache_lock) LOG("[vk] pipeline cache copies wait for the pipelines being made (Intel, #1587)\n");
        // (testing, #1554: Intel's legacy driver, API 1.3.215, faults in vkCmdBeginRendering on the terrain's 192x192 R16
        //  pass; SAVAGEWIND_VK_RENDER_LOCK=1: no pipeline is being made on another thread while a pass begins)
        // (the cause was another one, dummy_depth.h; SAVAGEWIND_VK_DUMMY_DEPTH=0 / 1 forces that fix off or on)
        e = getenv("SAVAGEWIND_VK_DUMMY_DEPTH");
        g_vk.dummy_depth = dummy_depth_wanted(drv.driverID, g_vk.props.apiVersion, e);
        if (g_vk.dummy_depth) LOG("[vk] passes without a depth target get a dummy one%s\n", e && *e ? "" : " (Intel's legacy driver, #1554)");
        g_vk.render_lock = getenv("SAVAGEWIND_VK_RENDER_LOCK") && atoi(getenv("SAVAGEWIND_VK_RENDER_LOCK"));
        if (g_vk.render_lock) LOG("[vk] passes begin with no pipeline being made (SAVAGEWIND_VK_RENDER_LOCK)\n");
        e = getenv("SAVAGEWIND_VK_SERIAL_PIPELINES");
        g_vk.pipeline_limit = e && *e ? atoi(e) : 0;
        if (g_vk.pipeline_limit < 0) g_vk.pipeline_limit = 0;
        if (g_vk.pipeline_limit) LOG("[vk] pipelines made at most %d at a time\n", g_vk.pipeline_limit);
    }
    {   // AMD's own shader compiler (its driver without "LLPC" in driverInfo: RDNA 2 and older on Windows) draws the sky
        // wrong from unoptimized SPIR-V (#359): its fragment shaders go through spirv-opt (spirv.c).
        // SAVAGEWIND_VK_OPT_FS=0 / 1 forces it off or on.
        const char *e = getenv("SAVAGEWIND_VK_OPT_FS");
        g_vk.amd_sc = g_vk.amd_proprietary && !strstr(drv.driverInfo, "LLPC");
        bool on = e && *e ? atoi(e) != 0 : g_vk.amd_sc;
        vk_spirv_optimize_fragments(on);
        if (on || g_vk.amd_sc)
            LOG("[vk] fragment shaders optimized (spirv-opt): %s\n", on ? g_vk.amd_sc ? "on, AMD's own shader compiler" : "on" : "off");
    }
    {   // (for bug reports: the driver's version, and whether ASTC textures reach the GPU as they are or decoded)
        VkFormatProperties ap;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_ASTC_4x4_UNORM_BLOCK, &ap);
        snprintf(g_driver_name, sizeof g_driver_name, "%s", drv.driverName);
        snprintf(g_driver_info, sizeof g_driver_info, "%s", drv.driverInfo);
        LOG("[vk] driver: %s %s (id %d), ASTC %s\n", drv.driverName, drv.driverInfo, (int)drv.driverID,
            ap.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT ? "sampled by the GPU" : "decoded on the CPU");
    }
    // SAVAGEWIND_VK_LEGACY=1: Alpha 2's setup, none of maintenance5, graphics pipeline libraries and attachment
    // feedback loops (SAVAGEWIND_VK_M5=1 / _GPL=1 / _FEEDBACK_LOOP=1 turn one back on). The 0.3.1 hotfix made it the
    // default on AMD's and Intel's Windows drivers, for a black window from Alpha 3 on (#85); that was their shader
    // caches, from another release or another setup (an RX 9070 XT and a ROG Ally run with all three once the caches
    // are cleared), which each release and setup now keeps apart. Without the three the ROG Ally ran at 12 fps.
    bool win_legacy = getenv("SAVAGEWIND_VK_LEGACY");
    if (win_legacy) LOG("[vk] %s: maintenance5, pipeline libraries and feedback loops left off\n", drv.driverName);
    bool fault = has_ext(ep, ne, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);  // device-lost diagnostics (vk_device_fault_report)
    if (fault) ext[n_ext++] = VK_EXT_DEVICE_FAULT_EXTENSION_NAME;
    g_fault_ext = fault;
    // Point lists drawn with vertex shaders that write no point size (the game has them): without maintenance5 the
    // size is undefined, and on RADV with graphics pipeline libraries the GPU hung within the first frames (Steam Deck).
    // With it the size is 1.0, as on the Switch.
    bool m5 = false;
    if (has_ext(ep, ne, VK_KHR_MAINTENANCE_5_EXTENSION_NAME) && !(win_legacy && !getenv("SAVAGEWIND_VK_M5"))) {
        VkPhysicalDeviceMaintenance5FeaturesKHR m5_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &m5_have};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
        m5 = m5_have.maintenance5;
    }
    if (m5) ext[n_ext++] = VK_KHR_MAINTENANCE_5_EXTENSION_NAME;
    g_m5 = m5;
    LOG("[vk] maintenance5 %s\n", m5 ? "on (unwritten point size is 1.0)" : win_legacy ? "off" : "not supported");
    // Color targets a draw samples while it writes them (exec.c resolve_feedback): a feedback loop with a barrier
    // inside the pass between such draws, instead of a copy of the target before each one. With
    // VK_KHR_unified_image_layouts the target stays in GENERAL layout. Without it (RADV, AMD's Windows driver; Vulkan
    // headers before 1.4.321) it is in ATTACHMENT_FEEDBACK_LOOP_OPTIMAL for the passes that loop (g_vk.feedback_layout,
    // exec.c begin_pass): on the Steam Deck the copies were half of the GPU's frame. SAVAGEWIND_VK_NO_FEEDBACK_LOOP=1:
    // copies, as before; SAVAGEWIND_VK_FEEDBACK_LAYOUT=1: the layout path where unified layouts exist too (testing).
    // RADV on GCN chips (Polaris, Vega and older) drew the loops wrong: the pause menus' blurred background came out
    // black and their cursor off its slot (RX 560, issue #90); RDNA (the Steam Deck, a 660M) is fine. Those take the
    // copies; SAVAGEWIND_VK_FEEDBACK_LOOP=1 turns the loops on there anyway.
    // Intel integrated GPUs (UHD / Iris Xe on Intel's Windows driver) drew them wrong as well: flickering text and UI
    // edges, white slivers in the sky, shredded menu labels (#352, #399); with the copies all of it went away, and 0.3.1
    // (copies) never had it. An Iris Plus on Mesa ANV had a wrong picture too (#342), never tied to the loops or
    // cleared of them. They take the copies. So does Intel Arc: an A770 on the Windows driver (101.9175) drew orange seams along
    // triangle edges in the world and none on the title screen, where no pass loops (#1421). Iris Xe on a Mesa from 25.2.8 on
    // draws them right (#1986): feedback_intel.h.
    bool intel_gpu = feedback_intel_copies(&g_vk.props, drv.driverID);
    // Vega (Renoir, Raven) draws the loops right: with the pipeline libraries off (below) the picture was correct at 45 to
    // 60 fps with the loops on and 8 to 12 fps with the copies (#291).
    bool gcn_off = ((radv_gcn() && !radv_vega()) || win_legacy || intel_gpu) && !getenv("SAVAGEWIND_VK_FEEDBACK_LOOP");
    bool fbl = !getenv("SAVAGEWIND_VK_NO_FEEDBACK_LOOP") && !gcn_off &&
               has_ext(ep, ne, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME) &&
               has_ext(ep, ne, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME);
#ifdef VK_KHR_unified_image_layouts
    bool uil = fbl && !getenv("SAVAGEWIND_VK_FEEDBACK_LAYOUT") && has_ext(ep, ne, VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME);
#else
    bool uil = false;
#endif
    // Pipelines linked from shaders compiled apart from the fixed state (exec.c, graphics pipeline libraries), when
    // the driver links them fast. SAVAGEWIND_VK_NO_GPL=1: whole pipelines, as before. RADV on RDNA 4 (Mesa 26.0, an
    // RX 9070 XT) hung the GPU ~46 s in, at the title screen, with them and ran without (#228); SAVAGEWIND_VK_GPL=1
    // turns them on there anyway.
    // RADV from a Mesa before 26.2: the world came out white with them, correct without, whatever the chip (#291, #332:
    // Vega 8 / Renoir and RX 580 on Mesa 25.2.8, an RX 580 on 26.0.8, a Legion Go S on SteamOS). On 26.2 they draw right
    // (RX 560, Renoir, the Steam Deck, RX 7900 XTX, 890M); SAVAGEWIND_VK_GPL=1 turns them on anyway.
    // Intel's Windows driver on its integrated GPUs crashed inside igvk64.dll with them, making pipelines in the
    // precompilation, the pre-warm or the game's start (UHD on driver 101.7080, Iris Xe on 101.7088); without them it
    // didn't, for both reporters, every time (#1502). SAVAGEWIND_VK_GPL=1 turns them on there anyway.
    bool intel_igpu_win = drv.driverID == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS &&
                          g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    bool gpl_off = (win_legacy || radv_gfx12() || radv_before_mesa_26_2() || intel_igpu_win) && !getenv("SAVAGEWIND_VK_GPL");
    bool gpl = !getenv("SAVAGEWIND_VK_NO_GPL") && !gpl_off && has_ext(ep, ne, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) &&
               has_ext(ep, ne, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
    // when each frame reached the display (SAVAGEWIND_LOG_PRESENT, tests: "present timing" below)
    bool pwait = getenv("SAVAGEWIND_LOG_PRESENT") && has_ext(ep, ne, VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
                 has_ext(ep, ne, VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
    // NVIDIA Reflex (reflex.c, Video > NVIDIA Reflex): enabled wherever the driver has it (unused it does nothing), so
    // the setting can be switched in game; it names frames by their present ids
#ifdef VK_NV_low_latency2
    bool ll2 = has_ext(ep, ne, VK_NV_LOW_LATENCY_2_EXTENSION_NAME) && has_ext(ep, ne, VK_KHR_PRESENT_ID_EXTENSION_NAME);
#else
    bool ll2 = false;
#endif

    // features the backend relies on (all present on current desktop drivers)
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT fbl_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT};
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR lr_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR, .pNext = &fbl_have};
#ifdef VK_KHR_unified_image_layouts
    VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR uil_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR,
                                                               .pNext = &fbl_have};
    if (uil) lr_have.pNext = &uil_have;
#endif
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, .pNext = fbl ? &lr_have : NULL};
    VkPhysicalDeviceFeatures2 have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                      .pNext = gpl ? (void *)&gpl_have : fbl ? (void *)&lr_have : NULL};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &have);
    g_vk.sparse_buffer = false;
    g_vk.sparse_nonresident_strict = false;

    if (plat_guest_sparse_heap_enabled() || g_vk.heap_mirror) {
        g_vk.sparse_buffer =
            have.features.sparseBinding &&
            have.features.sparseResidencyBuffer;

        g_vk.sparse_nonresident_strict =
            g_vk.props.sparseProperties.residencyNonResidentStrict;
    }
    LOG("[vk] sparse buffer feature enablement %s; nonresident strict %s\n",
        g_vk.sparse_buffer && g_vk.sparse_queue ? "available on selected queue" : "unavailable on selected queue/device",
        g_vk.sparse_nonresident_strict ? "yes" : "no");
    if (gpl) {
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gp = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &gp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        g_vk.gpl = !g_vk.api12 && gpl_have.graphicsPipelineLibrary && gp.graphicsPipelineLibraryFastLinking;
    }
    if (g_vk.gpl) {
        ext[n_ext++] = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME;
        ext[n_ext++] = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME;
    }
    // SAVAGEWIND_VK_SHADER_STATS=1: the driver's statistics of every whole pipeline (exec.c, "[shstat]" in the log);
    // =2: its code listings of the fragment shaders as well (build/isa)
    g_vk.shader_stats = getenv("SAVAGEWIND_VK_SHADER_STATS") && has_ext(ep, ne, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
    if (g_vk.shader_stats) ext[n_ext++] = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;
    LOG("[vk] graphics pipeline libraries %s\n", g_vk.gpl ? "on (shaders compiled apart from the fixed state)"
                                                 : gpl_off && radv_before_mesa_26_2() ? "off (RADV before Mesa 26.2)"
                                                 : gpl_off && intel_igpu_win ? "off (Intel integrated GPU on Windows, #1502)"
                                                                                      : "off");
    g_vk.feedback_loop = fbl && fbl_have.attachmentFeedbackLoopLayout && lr_have.dynamicRenderingLocalRead;
#ifdef VK_KHR_unified_image_layouts
    uil = uil && uil_have.unifiedImageLayouts;
#endif
    g_vk.feedback_layout = g_vk.feedback_loop && !uil;
    if (g_vk.feedback_loop) {
        ext[n_ext++] = VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME;
        ext[n_ext++] = VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME;
#ifdef VK_KHR_unified_image_layouts
        if (uil) ext[n_ext++] = VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME;
#endif
    }
    LOG("[vk] attachment feedback loops %s\n", gcn_off ? win_legacy ? "off (target copies)" : intel_gpu ? "off on Intel GPUs (target copies)" : "off on this GCN chip (target copies)"
                                               : !g_vk.feedback_loop ? "off (target copies)"
                                               : g_vk.feedback_layout ? "on (feedback loop layout)" : "on");
    // What the driver has of the features asked for below: only those are asked for (a driver refuses the device for
    // one it lacks, VK_ERROR_FEATURE_NOT_PRESENT: Turnip on an Adreno 830, #207), and each one missing is logged
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT div_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .pNext = g_vk.divisor ? &div_have : NULL};
    VkPhysicalDeviceFaultFeaturesEXT ff_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT,
                                                .pNext = g_vk.custom_border ? (void *)&cbc_have
                                                         : g_vk.divisor ? (void *)&div_have : NULL};
    VkPhysicalDeviceVulkan13Features f13_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                                 .pNext = fault ? &ff_have : ff_have.pNext};
    VkPhysicalDeviceVulkan12Features f12_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13_have};
    VkPhysicalDeviceVulkan11Features f11_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12_have};
    VkPhysicalDeviceFeatures2 have2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11_have};
    // A 1.2 driver (g_vk.api12): the extensions' own feature structures in place of VkPhysicalDeviceVulkan13Features,
    // asked here and turned on below; f13_have gets what they say, so the rest reads one structure either way.
    VkPhysicalDeviceDynamicRenderingFeaturesKHR dr12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR,
                                                        .pNext = f13_have.pNext};
    VkPhysicalDeviceSynchronization2FeaturesKHR s212 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR,
                                                        .pNext = &dr12};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds212 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT, .pNext = &s212};
    VkPhysicalDeviceMaintenance4FeaturesKHR m412 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES_KHR};
    VkPhysicalDeviceShaderDemoteToHelperInvocationFeaturesEXT dm12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES_EXT};
    VkPhysicalDeviceShaderTerminateInvocationFeaturesKHR tm12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES_KHR};
    void *head12 = &eds212;
    bool m4_ext = false, dm_ext = false, tm_ext = false;
    if (g_vk.api12) {
        if ((m4_ext = has_ext(ep, ne, VK_KHR_MAINTENANCE_4_EXTENSION_NAME))) m412.pNext = head12, head12 = &m412;
        if ((dm_ext = has_ext(ep, ne, VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME))) dm12.pNext = head12, head12 = &dm12;
        if ((tm_ext = has_ext(ep, ne, VK_KHR_SHADER_TERMINATE_INVOCATION_EXTENSION_NAME))) tm12.pNext = head12, head12 = &tm12;
        f12_have.pNext = head12;
    }
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &have2);
    if (g_vk.api12) {
        if (!dr12.dynamicRendering || !s212.synchronization2 || !eds212.extendedDynamicState2)
            FATAL("the Vulkan 1.2 driver names dynamic rendering, synchronization2 and extended dynamic state 2 but has "
                  "one of them off (%d %d %d)\n", dr12.dynamicRendering, s212.synchronization2, eds212.extendedDynamicState2);
        f13_have.dynamicRendering = dr12.dynamicRendering;
        f13_have.synchronization2 = s212.synchronization2;
        f13_have.maintenance4 = m412.maintenance4;
        f13_have.shaderDemoteToHelperInvocation = dm12.shaderDemoteToHelperInvocation;
        f13_have.shaderTerminateInvocation = tm12.shaderTerminateInvocation;
        for (size_t i = 0; i < sizeof k_api12_ext / sizeof *k_api12_ext; i++)
            if (strcmp(k_api12_ext[i], VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)) ext[n_ext++] = k_api12_ext[i];  // (that one: below)
        if (m4_ext && m412.maintenance4) ext[n_ext++] = VK_KHR_MAINTENANCE_4_EXTENSION_NAME;
        if (dm_ext && dm12.shaderDemoteToHelperInvocation) ext[n_ext++] = VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME;
        if (tm_ext && tm12.shaderTerminateInvocation) ext[n_ext++] = VK_KHR_SHADER_TERMINATE_INVOCATION_EXTENSION_NAME;
    }
#define WANT(have, name) (have.name ? VK_TRUE : (LOG("[vk] warning: the driver lacks " #name "\n"), VK_FALSE))
    if (fault && !ff_have.deviceFault) fault = g_fault_ext = false;
    if (g_vk.custom_border && !(cbc_have.customBorderColors && cbc_have.customBorderColorWithoutFormat)) {
        LOG("[vk] custom border colors without a format not supported: standard border colors\n");
        g_vk.custom_border = false;
    }
    if (g_vk.divisor && !div_have.vertexAttributeInstanceRateDivisor) {
        LOG("[vk] vertex attribute divisors not supported\n");
        g_vk.divisor = false;
    }
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT div = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
        .vertexAttributeInstanceRateDivisor = VK_TRUE, .vertexAttributeInstanceRateZeroDivisor = VK_FALSE};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .customBorderColors = VK_TRUE,
        .customBorderColorWithoutFormat = VK_TRUE, .pNext = g_vk.divisor ? &div : NULL};
    VkPhysicalDeviceMaintenance5FeaturesKHR m5_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR,
                                                     .maintenance5 = VK_TRUE,
                                                     .pNext = g_vk.custom_border ? (void *)&cbc : g_vk.divisor ? (void *)&div : NULL};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .dynamicRendering = WANT(f13_have, dynamicRendering),
                                            .synchronization2 = WANT(f13_have, synchronization2),
                                            .shaderDemoteToHelperInvocation = WANT(f13_have, shaderDemoteToHelperInvocation),
                                            .shaderTerminateInvocation = WANT(f13_have, shaderTerminateInvocation),
                                            .maintenance4 = WANT(f13_have, maintenance4),
                                            .pipelineCreationCacheControl = g_vk.gpl && f13_have.pipelineCreationCacheControl,
                                            .pNext = m5 ? (void *)&m5_on : g_vk.custom_border ? (void *)&cbc
                                                                         : g_vk.divisor ? (void *)&div : NULL};
    {   // 16-bit floats in shaders where the device has them (the FSR 3 upscaler's shaders: vulkan/fsr3.cpp)
        VkPhysicalDeviceVulkan12Features q12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceVulkan11Features q11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &q12};
        VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q11};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
        g_vk.fp16 = q12.shaderFloat16 && q11.uniformAndStorageBuffer16BitAccess && q11.storageBuffer16BitAccess &&
                    q.features.shaderInt16;
        // AMD's Windows driver for its older cards (RX 400 / 500, Vega: the branch without maintenance5) ended the game
        // while FSR 3 made its pipelines, two of them in 32 bits already (#1611): all of them in 32 bits there
        // (SAVAGEWIND_VK_FP16=0 / 1: off on any GPU, on there)
        const char *f16 = getenv("SAVAGEWIND_VK_FP16");
        if (g_vk.fp16 && (f16 ? !atoi(f16) : drv.driverID == VK_DRIVER_ID_AMD_PROPRIETARY && !m5)) {
            g_vk.fp16 = false;
            LOG("[vk] 16-bit shaders off%s\n", f16 ? "" : " (AMD's driver for older cards, #1611)");
        }
    }
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .shaderFloat16 = g_vk.fp16,
                                            .timelineSemaphore = WANT(f12_have, timelineSemaphore),
                                            .shaderInt8 = WANT(f12_have, shaderInt8),
                                            .samplerMirrorClampToEdge = WANT(f12_have, samplerMirrorClampToEdge),
                                            .uniformAndStorageBuffer8BitAccess = WANT(f12_have, uniformAndStorageBuffer8BitAccess),
                                            .storageBuffer8BitAccess = WANT(f12_have, storageBuffer8BitAccess),
                                            .scalarBlockLayout = WANT(f12_have, scalarBlockLayout),
                                            // (exec.c vk_translator_setup: shader global memory through addresses;
                                            // DLSS Frame Generation's NGX wants it too)
                                            .bufferDeviceAddress = maxwell_gmem_bda || (ngx_bda && WANT(f12_have, bufferDeviceAddress)),
                                            .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                            .storageBuffer16BitAccess = WANT(f11_have, storageBuffer16BitAccess),
                                            .uniformAndStorageBuffer16BitAccess = g_vk.fp16, .pNext = &f12};
    if (g_vk.api12) {  // (the extensions' structures, holding what the driver has, in place of f13; f13's own chain after)
        void *h12 = &eds212;
        dr12.pNext = f13.pNext;
        if (m4_ext && m412.maintenance4) m412.pNext = h12, h12 = &m412;
        if (dm_ext && dm12.shaderDemoteToHelperInvocation) dm12.pNext = h12, h12 = &dm12;
        if (tm_ext && tm12.shaderTerminateInvocation) tm12.pNext = h12, h12 = &tm12;
        f12.pNext = h12;
    }
#undef WANT
    VkPhysicalDeviceFaultFeaturesEXT ff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT, .deviceFault = VK_TRUE,
                                           .pNext = &f11};
    VkPhysicalDeviceAddressBindingReportFeaturesEXT abr = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT,
                                                           .reportAddressBinding = VK_TRUE, .pNext = fault ? (void *)&ff : (void *)&f11};
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT fbl_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT, .attachmentFeedbackLoopLayout = VK_TRUE,
        .pNext = addr_report ? (void *)&abr : fault ? (void *)&ff : (void *)&f11};
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR lr_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR, .dynamicRenderingLocalRead = VK_TRUE,
        .pNext = &fbl_on};
#ifdef VK_KHR_unified_image_layouts
    VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR uil_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR,
                                                             .unifiedImageLayouts = VK_TRUE, .pNext = &fbl_on};
    if (uil) lr_on.pNext = &uil_on;
#endif
    void *chain = g_vk.feedback_loop ? (void *)&lr_on : addr_report ? (void *)&abr : fault ? (void *)&ff : (void *)&f11;
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, .graphicsPipelineLibrary = VK_TRUE,
        .pNext = chain};
    void *next_feature = g_vk.gpl ? (void *)&gpl_on : chain;
#ifdef VK_EXT_pageable_device_local_memory
    VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT pageable_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT,
        .pageableDeviceLocalMemory = VK_TRUE, .pNext = next_feature};
    if (g_vk.pageable_device_local_memory) next_feature = &pageable_on;
#endif
    VkPhysicalDeviceMemoryPriorityFeaturesEXT priority_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT, .memoryPriority = VK_TRUE,
        .pNext = next_feature};
    if (g_vk.memory_priority) next_feature = &priority_on;
    VkPhysicalDeviceProvokingVertexFeaturesEXT pv_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT,
                                                         .provokingVertexLast = VK_TRUE, .pNext = next_feature};
    if (g_vk.provoking_last) next_feature = &pv_on;
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pe_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, .pipelineExecutableInfo = VK_TRUE,
        .pNext = next_feature};
    if (g_vk.shader_stats) next_feature = &pe_on;
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = next_feature};
    // Ray tracing (raytrace.c, SAVAGEWIND_RT=1): acceleration structures and ray queries, where the device has them
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .accelerationStructure = VK_TRUE};
    VkPhysicalDeviceRayQueryFeaturesKHR rq_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
                                                 .rayQuery = VK_TRUE, .pNext = &as_on};
    bool rtr = false;
    {   // (looked at whether asked for or not: the options' rows are greyed where it can't run)
        VkPhysicalDeviceAccelerationStructureFeaturesKHR as_have = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceRayQueryFeaturesKHR rq_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
                                                       .pNext = &as_have};
        VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &rq_have};
        bool names = has_ext(ep, ne, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) && has_ext(ep, ne, VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
                     has_ext(ep, ne, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        if (names) vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
        rtr = names && as_have.accelerationStructure && rq_have.rayQuery && f12_have.bufferDeviceAddress &&
              have.features.vertexPipelineStoresAndAtomics && g_vk.props.limits.maxPushConstantsSize >= RTR_PUSH_OFF + RTR_PUSH;
        rtr_set_supported(rtr);
        if (!rtr_wanted()) rtr = false;
        else if (rtr) {
            ext[n_ext++] = VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME;
            ext[n_ext++] = VK_KHR_RAY_QUERY_EXTENSION_NAME;
            ext[n_ext++] = VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME;
            f12.bufferDeviceAddress = VK_TRUE;
            as_on.pNext = f.pNext;
            f.pNext = &rq_on;
        } else {
            LOG("[rt] ray tracing asked for but not possible here: extensions %d, acceleration structure %d, "
                "ray query %d, buffer addresses %d, vertex stores %d, push constants %u\n", names, as_have.accelerationStructure,
                rq_have.rayQuery, f12_have.bufferDeviceAddress, have.features.vertexPipelineStoresAndAtomics,
                g_vk.props.limits.maxPushConstantsSize);
        }
    }
    VkPhysicalDeviceFeatures *b = &f.features, *h = &have.features;
    b->independentBlend = h->independentBlend;
    b->dualSrcBlend = h->dualSrcBlend;
    b->fillModeNonSolid = h->fillModeNonSolid;
    b->samplerAnisotropy = h->samplerAnisotropy;
    g_vk.feat_aniso = h->samplerAnisotropy;
    b->shaderStorageImageExtendedFormats = h->shaderStorageImageExtendedFormats;
    g_vk.storage_ext = h->shaderStorageImageExtendedFormats;
    b->textureCompressionBC = h->textureCompressionBC;
    // (textures.c samples ASTC images as they are wherever the driver lists the formats: the feature has to be on)
    b->textureCompressionASTC_LDR = h->textureCompressionASTC_LDR;
    b->shaderInt64 = h->shaderInt64;
    b->shaderInt16 = g_vk.fp16;
    b->depthBiasClamp = h->depthBiasClamp;
    b->depthClamp = h->depthClamp;
    g_vk.depth_clamp = h->depthClamp;
    b->occlusionQueryPrecise = h->occlusionQueryPrecise;
    g_vk.occlusion_precise = h->occlusionQueryPrecise;
    b->largePoints = h->largePoints;
    b->wideLines = h->wideLines;
    g_vk.wide_lines = h->wideLines;
    b->imageCubeArray = h->imageCubeArray;
    b->sampleRateShading = h->sampleRateShading;
    b->fragmentStoresAndAtomics = h->fragmentStoresAndAtomics;
    b->vertexPipelineStoresAndAtomics = h->vertexPipelineStoresAndAtomics;
    b->robustBufferAccess = h->robustBufferAccess;  // guest shaders index cbufs freely: keep OOB reads harmless
    if (getenv("SAVAGEWIND_FSR4_TEST") && atoi(getenv("SAVAGEWIND_FSR4_TEST")) == 2) {  // (fsr_api.cpp's test, #1610)
        b->robustBufferAccess = VK_FALSE;
        LOG("[vk] bounds checks on buffers off (SAVAGEWIND_FSR4_TEST=2)\n");
    }
    if (getenv("SAVAGEWIND_FSR4_TEST") && atoi(getenv("SAVAGEWIND_FSR4_TEST")) == 3 && fsr_api_present()) {
        // (what AMD's own sample turns on for its library, off on this device otherwise)
        b->shaderStorageImageWriteWithoutFormat = h->shaderStorageImageWriteWithoutFormat;
        b->shaderStorageImageReadWithoutFormat = h->shaderStorageImageReadWithoutFormat;
        b->shaderImageGatherExtended = h->shaderImageGatherExtended;
        f12.vulkanMemoryModel = f12_have.vulkanMemoryModel;
        f12.vulkanMemoryModelDeviceScope = f12_have.vulkanMemoryModelDeviceScope;
        f12.shaderSubgroupExtendedTypes = f12_have.shaderSubgroupExtendedTypes;
        f12.shaderStorageBufferArrayNonUniformIndexing = f12_have.shaderStorageBufferArrayNonUniformIndexing;
        f12.descriptorBindingPartiallyBound = f12_have.descriptorBindingPartiallyBound;
        LOG("[vk] the features of AMD's sample that the game does without: on (SAVAGEWIND_FSR4_TEST=3)\n");
    }
    b->shaderClipDistance = h->shaderClipDistance;
    b->sparseBinding = g_vk.sparse_buffer && g_vk.sparse_queue;
    b->sparseResidencyBuffer = b->sparseBinding;
    if (!h->shaderInt64) LOG("[vk] warning: no shaderInt64 (64-bit address math in shaders)\n");
    VkPhysicalDevicePresentWaitFeaturesKHR pw_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
    VkPhysicalDevicePresentIdFeaturesKHR pid_have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR,
                                                     .pNext = &pw_have};
    if (pwait || ll2) {
        VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &pid_have};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
        pwait = pwait && pid_have.presentId && pw_have.presentWait;
        ll2 = ll2 && pid_have.presentId;
    }
    VkPhysicalDevicePresentWaitFeaturesKHR pw_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, .presentWait = VK_TRUE, .pNext = f.pNext};
    VkPhysicalDevicePresentIdFeaturesKHR pid_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR,
                                                   .presentId = VK_TRUE, .pNext = pwait ? (void *)&pw_on : f.pNext};
    if (pwait || ll2) {
        f.pNext = &pid_on;
        ext[n_ext++] = VK_KHR_PRESENT_ID_EXTENSION_NAME;
    }
    if (pwait) ext[n_ext++] = VK_KHR_PRESENT_WAIT_EXTENSION_NAME;
#ifdef VK_NV_low_latency2
    if (ll2) ext[n_ext++] = VK_NV_LOW_LATENCY_2_EXTENSION_NAME;
#endif
    g_vk.present_wait = pwait;
    g_vk.present_id = pwait || ll2;
    g_vk.low_latency = ll2;
    LOG("[reflex] NVIDIA Reflex (VK_NV_low_latency2) %s\n", ll2 ? "available" : "not offered by this driver");
    // The draws' depth test enable is dynamic state (Vulkan 1.3 core). Mesa 26.3+ RADV (ccb8eb5c) then gives fragment
    // shaders that write depth a PS epilog, but only sets up its epilog cache when the EXT extendedDynamicState feature
    // is on: without it a draw crashed in radv_shader_part_cache_get (RX 9060 XT, Mesa 27.0-devel). Asked for wherever
    // the driver has it, so the cache exists; it changes nothing else (the same state is already core).
    bool eds = false;
    if (has_ext(ep, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)) {
        VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds_have = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &eds_have};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
        eds = eds_have.extendedDynamicState;
    }
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT, .extendedDynamicState = VK_TRUE,
        .pNext = f.pNext};
    if (eds) {
        f.pNext = &eds_on;
        ext[n_ext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME;
    }
    // AMD FSR 4 (vulkan/fsr_api.h): AMD's upscaler DLL runs its network with cooperative matrices (FP8 on the RX 9000,
    // INT8 on older Radeons), integer dot products, compute derivatives and a chosen subgroup size. They go on
    // only for an AMD Radeon with the DLLs next to the game; each only where the driver has it (fsr_api_probe says
    // after the device is made whether AMD's DLL then offers FSR 4).
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
                                                            .cooperativeMatrix = VK_TRUE};
#ifdef VK_EXT_shader_float8
    VkPhysicalDeviceShaderFloat8FeaturesEXT f8_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT,
                                                     .shaderFloat8 = VK_TRUE, .shaderFloat8CooperativeMatrix = VK_TRUE};
#endif
#ifdef VK_KHR_compute_shader_derivatives
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR deriv_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
#endif
#ifndef _WIN32
    VkPhysicalDeviceDescriptorBufferFeaturesEXT db_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT,
                                                         .descriptorBuffer = VK_TRUE};
#endif
    // (fsr_api.cpp: AMD's own pipelines without this device's bounds checks on buffers, robustBufferAccess above)
    VkPhysicalDevicePipelineRobustnessFeaturesEXT pr_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT,
                                                           .pipelineRobustness = VK_TRUE};
    if ((g_vk.props.vendorID == 0x1002 || getenv("SAVAGEWIND_FSR4_TEST")) && fsr_api_present() &&
        has_ext(ep, ne, VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME)) {
        VkPhysicalDevicePipelineRobustnessFeaturesEXT q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 q2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &q2);
        if (q.pipelineRobustness) {
            ext[n_ext++] = VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME;
            pr_on.pNext = f.pNext, f.pNext = &pr_on;
            pipeline_robustness = true;
        }
    }
    if (g_vk.props.vendorID == 0x1002 && fsr_api_present()) {
        const char *got[5];
        int n_got = 0;
        bool coop = has_ext(ep, ne, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
        if (coop) {
            VkPhysicalDeviceCooperativeMatrixFeaturesKHR q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
            VkPhysicalDeviceFeatures2 q2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &q2);
            coop = q.cooperativeMatrix;
        }
        if (coop) {
            ext[n_ext++] = VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
            coop_on.pNext = f.pNext, f.pNext = &coop_on;
            got[n_got++] = "cooperative matrix";
        }
#ifdef VK_EXT_shader_float8
        bool f8 = has_ext(ep, ne, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
        if (f8) {
            VkPhysicalDeviceShaderFloat8FeaturesEXT q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
            VkPhysicalDeviceFeatures2 q2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &q2);
            f8 = q.shaderFloat8 && q.shaderFloat8CooperativeMatrix;  // (AMD's sample wants both, or neither)
        }
        if (f8) {
            ext[n_ext++] = VK_EXT_SHADER_FLOAT8_EXTENSION_NAME;
            f8_on.pNext = f.pNext, f.pNext = &f8_on;
            got[n_got++] = "FP8";
        }
#endif
#ifdef VK_KHR_compute_shader_derivatives
        bool dv = has_ext(ep, ne, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
        if (dv) {
            VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR q = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
            VkPhysicalDeviceFeatures2 q2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &q2);
            deriv_on.computeDerivativeGroupLinear = q.computeDerivativeGroupLinear;
            deriv_on.computeDerivativeGroupQuads = q.computeDerivativeGroupQuads;
            dv = q.computeDerivativeGroupLinear || q.computeDerivativeGroupQuads;
        }
        if (dv) {
            ext[n_ext++] = VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME;
            deriv_on.pNext = f.pNext, f.pNext = &deriv_on;
            got[n_got++] = "compute derivatives";
        }
#endif
#ifndef _WIN32
        // (fsr4-vk binds its descriptors from buffers, by address; it refuses a device without the extension)
        bool db = has_ext(ep, ne, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME) && f12_have.bufferDeviceAddress;
        if (db) {
            VkPhysicalDeviceDescriptorBufferFeaturesEXT q = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT};
            VkPhysicalDeviceFeatures2 q2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &q2);
            db = q.descriptorBuffer;
        }
        if (db) {
            ext[n_ext++] = VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME;
            db_on.pNext = f.pNext, f.pNext = &db_on;
            f12.bufferDeviceAddress = VK_TRUE;
            got[n_got++] = "descriptor buffer";
        }
#endif
        // (Vulkan 1.3 core, in the f13 above)
        f13.shaderIntegerDotProduct = f13_have.shaderIntegerDotProduct;
        f13.subgroupSizeControl = f13_have.subgroupSizeControl;
        f13.computeFullSubgroups = f13_have.computeFullSubgroups;
        char list[96] = "";
        for (int i = 0; i < n_got; i++) snprintf(list + strlen(list), sizeof list - strlen(list), "%s%s", i ? ", " : "", got[i]);
        LOG("[vk] AMD FSR 4 device features: %s%s integer dot product %s, subgroup size control %s\n", list, n_got ? "," : "none,",
            f13.shaderIntegerDotProduct ? "on" : "off", f13.subgroupSizeControl && f13.computeFullSubgroups ? "on" : "off");
    }
    float prio[2] = {1.0f, 1.0f};
    // One queue: frames are presented on the game's own. A second one that presented (present thread below) went
    // wrong with others' code on it: NVIDIA's GPUs before Turing faulted writing to GPU address 0 within the first
    // frames (#36: GTX 1050 / 1050 Ti / 1050 Mobile, Quadro P1000), and OBS's Game Capture, which copies the image
    // inside its vkQueuePresentKHR on that queue without waiting for the game's, showed black or broken frames (#293).
    // Since driver calls went to a thread of their own (record.c) presenting there costs nothing: RTX 3060, visible,
    // fullscreen and windowed, at 120 fps with VSync and unlimited, the same or 1-3 fps more than with the second
    // queue. SAVAGEWIND_VK_PRESENT_THREAD=1: two queues and the present thread, as before (testing).
    const char *pt_env = getenv("SAVAGEWIND_VK_PRESENT_THREAD");
    bool two_q = g_vk.qfam_count >= 2 && pt_env && strcmp(pt_env, "0") != 0;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_vk.qfam,
                                  .queueCount = two_q ? 2 : 1, .pQueuePriorities = prio};
    {   // (each once: NGX's list, above, may name one the device enables for itself below)
        uint32_t k = 0;
        for (uint32_t i = 0; i < n_ext; i++) {
            bool dup = false;
            for (uint32_t j = 0; j < k; j++) dup |= !strcmp(ext[j], ext[i]);
            if (!dup) ext[k++] = ext[i];
        }
        n_ext = k;
    }
    add_features((VkBaseOutStructure *)&f, xess_features, (const VkBaseOutStructure *)&have2);
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &qi, .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext};
    VK_CHECK(vkCreateDevice(g_vk.phys, &di, NULL, &g_vk.dev));
#ifdef __linux__
    {  // (after the instance's layers loaded: this exit handler runs before their teardown, #1808)
        static bool first_hooked;
        if (!first_hooked) first_hooked = true, atexit(vk_exit_first);
    }
#endif
    g_vk.scalar_block = f12_have.scalarBlockLayout;  // (WANT above turned it on where the device has it)
    free(ep);  // (read up to here: extended dynamic state and the FSR 4 checks above, #488)
    vk13_load();
    rtr_device_ready(rtr);
    fsr_api_probe(g_vk.dev, g_vk.phys);  // (logs what AMD's FSR DLLs offer this device; a no-op without them)
    xess_probe(g_vk.inst, g_vk.dev, g_vk.phys);  // (makes the XeSS context where libxess.dll is next to the game)
    if (g_settings.upscaler == UPSCALE_FSR4 && !fsr4_available()) {  // (a settings file from a PC with an AMD Radeon)
        g_settings.upscaler = fsr3_available() && fsr3_upscaler_enabled() ? UPSCALE_FSR3 : UPSCALE_SPATIAL;
        int why = fsr4_state();
        LOG("[fsr] the Upscaler setting is FSR 4, which can't run here (%s): %s instead\n",
            why == FSR4_NOT_AMD ? "not an AMD Radeon" : why == FSR4_NO_LIBRARY ? "no AMD library for it"
                                                                              : "not offered for this GPU or its driver",
            g_settings.upscaler == UPSCALE_FSR3 ? "FSR 3" : "FSR 1");
    }
    if (g_settings.upscaler == UPSCALE_XESS && !xess_available()) {  // (a settings file from a PC with libxess.dll)
        g_settings.upscaler = fsr3_available() && fsr3_upscaler_enabled() ? UPSCALE_FSR3 : UPSCALE_SPATIAL;
        LOG("[xess] XeSS is not offered here (libxess.dll missing, or the GPU or driver can't run it): upscaler %d instead\n",
            g_settings.upscaler);
    }
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);
    g_vk.present_queue = g_vk.queue;
    if (qi.queueCount == 2) vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 1, &g_vk.present_queue);
    if (plat_guest_sparse_heap_enabled()) {
        sparse_host_import_probe();
    }
    static const char *const device_types[] = {"other", "integrated", "discrete", "virtual", "cpu"};
    int device_type = (int)g_vk.props.deviceType;
    const char *type_name = device_type >= 0 && device_type < (int)(sizeof device_types / sizeof *device_types)
                                ? device_types[device_type] : "unknown";
    const char *probe = !plat_guest_sparse_heap_enabled() ? "not run" :
                        g_vk.sparse_host_import ? "passed" : "failed";
    const char *override = getenv("SAVAGEWIND_VK_SPARSE_HEAP");
    LOG("[vk] sparse heap path: %s, adapter \"%s\", vendor %#06x, type %s, setting %s, override %s, host-import probe %s\n",
        plat_guest_sparse_heap_enabled() ? "enabled" : "disabled", g_vk.props.deviceName, g_vk.props.vendorID,
        type_name,
        sparse_heap_modes[g_settings.sparse_heap >= 0 && g_settings.sparse_heap < SPARSE_HEAP_COUNT ?
                              g_settings.sparse_heap : SPARSE_HEAP_AUTO],
        override ? override : "unset", probe);

    VmaAllocatorCreateInfo ai = {.physicalDevice = g_vk.phys, .device = g_vk.dev, .instance = g_vk.inst,
                                 .vulkanApiVersion = g_vk.api12 ? VK_API_VERSION_1_2 : VK_API_VERSION_1_3};
    VmaVulkanFunctions vfn;
    vram_allocator_setup(&ai, &vfn, mem_budget);
#ifdef VK_EXT_memory_priority
    if (g_vk.memory_priority) ai.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT;
#endif
    VK_CHECK(vmaCreateAllocator(&ai, &g_vk.vma));
    vram_start();
    vk_reflex_init();

    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &g_vk.timeline));
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_vk.pool));

    pipeline_cache_load();
    // NGX on the device just made. Optional: without NVIDIA's DLLs or an RTX driver the renderer runs as before; a
    // settings file asking for DLSS gets FSR 1, and one asking for DLSS Frame Generation AMD FSR 3 (fg_wanted)
    vk_dlss_init();
    if (g_settings.upscaler == UPSCALE_DLSS && !vk_dlss_available()) {
        g_settings.upscaler = UPSCALE_FSR1;
        LOG("[dlss] unavailable: FSR 1 instead\n");
    }
    pthread_t saver;
    pthread_create(&saver, NULL, pc_saver, NULL);
}

// ================================================================== pipeline cache
// cache/vk_pipelines.bin: PcHeader, then the driver's pipeline cache data. The header says what the data is good
// for - this GPU, this driver, this build of the shader translator - and checks it is whole: with any of that
// different, or the file damaged or cut short, the cache starts empty (the file is replaced at the next save). The
// driver checks its own header too, and data it rejects starts the cache empty as well.
// Saved at exit and, while the game runs, from a thread of its own a few seconds after new pipelines stop coming
// (at most every 30 s, at least every 2 minutes while there are new ones), so a crash loses little. A temporary
// file replaces the old one only once complete. SAVAGEWIND_VK_NO_PIPELINE_CACHE=1: neither loaded nor saved.
// cache/vk_precompiled.bin (with graphics pipeline libraries): the libraries of every shader of the game, made by the
// precompilation (precompile.c) and only read while playing - ~0.85 GB that each save of vk_pipelines.bin would
// otherwise write again. exec.c looks a shader's library up there first (failing instead of compiling when it is not
// there) and makes it into pcache when missing. Same header and checks.
#define PC_VERSION 1
typedef struct {
    char magic[8];  // "SWPCACHE"
    uint32_t version, vendor, device, driver;
    uint8_t uuid[VK_UUID_SIZE];
    char shaders[64];  // vk_shader_version()
    uint64_t size, hash;  // of the data after the header
} PcHeader;

const char *vk_shader_version(void);
void vk_cache_path(char *out, size_t n, const char *name);
static _Atomic int pc_new;         // pipelines made since the last save that the cache did not have
static _Atomic uint64_t pc_new_at; // when the last one was made (ms)
static uint64_t pc_saved_at;
static pthread_mutex_t pc_save_lock = PTHREAD_MUTEX_INITIALIZER;
static bool pc_off;

static const char PC_NO_FILE[] = "no file yet", PC_NO_MEMORY[] = "not enough memory to read it";

static uint64_t data_hash(const void *p, size_t n) { return hash64(0xcbf29ce484222325ull ^ n, p, n); }

static void pc_header(PcHeader *h) {
    memset(h, 0, sizeof *h);
    memcpy(h->magic, "SWPCACHE", 8);
    h->version = PC_VERSION;
    h->vendor = g_vk.props.vendorID;
    h->device = g_vk.props.deviceID;
    h->driver = g_vk.props.driverVersion;
    memcpy(h->uuid, g_vk.props.pipelineCacheUUID, VK_UUID_SIZE);
    // and the device setup the pipelines were built for: maintenance5, pipeline libraries, feedback loops (in the
    // layout or not). Pipelines of one setup read back in another hung AMD's Windows driver at the first frame (#85).
    snprintf(h->shaders, sizeof h->shaders, "%s/%c%c%c", vk_shader_version(), g_m5 ? 'm' : '-', g_vk.gpl ? 'g' : '-',
             !g_vk.feedback_loop ? '-' : g_vk.feedback_layout ? 'L' : 'f');
}

// The data of a cache file, or NULL with *why saying what is wrong with it.
static void *pc_read(FILE *f, size_t *size, const char **why) {
    PcHeader h, want;
    pc_header(&want);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < (long)sizeof h || fread(&h, sizeof h, 1, f) != 1) { *why = "too short"; return NULL; }
    if (memcmp(h.magic, "SWPC", 4) && n > 16 + VK_UUID_SIZE) {
        // the format before the header (the driver's data alone, saved at exit only): taken once if the driver's own
        // header says it is for this GPU and driver; the next save writes the new format
        uint8_t *d = malloc((size_t)n);
        uint32_t w[4];
        fseek(f, 0, SEEK_SET);
        if (d && fread(d, 1, (size_t)n, f) == (size_t)n && (memcpy(w, d, 16), w[0] >= 16 + VK_UUID_SIZE) &&
            w[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && w[2] == want.vendor && w[3] == want.device &&
            !memcmp(d + 16, want.uuid, VK_UUID_SIZE)) {
            *size = (size_t)n;
            *why = "older format, taken";
            atomic_store(&pc_new, 1);  // (rewritten in the new format at the next save)
            return d;
        }
        free(d);
        *why = "older format, for another GPU or driver";
        return NULL;
    }
    if (memcmp(h.magic, want.magic, 8) || h.version != want.version) { *why = "older format"; return NULL; }
    if (h.vendor != want.vendor || h.device != want.device) { *why = "made on another GPU"; return NULL; }
    if (h.driver != want.driver || memcmp(h.uuid, want.uuid, VK_UUID_SIZE)) { *why = "made with another driver"; return NULL; }
    if (memcmp(h.shaders, want.shaders, sizeof h.shaders)) {
        const char *slash = strrchr(want.shaders, '/');  // (the device setup is after the last slash)
        size_t n = slash ? (size_t)(slash - want.shaders) : sizeof h.shaders;
        *why = memcmp(h.shaders, want.shaders, n) ? "made by another shader translator build" : "made for another device setup";
        return NULL;
    }
    if (h.size != (uint64_t)n - sizeof h) { *why = "cut short"; return NULL; }
    uint8_t *d = malloc(h.size ? h.size : 1);
    if (!d) { *why = PC_NO_MEMORY; return NULL; }  // (the file may be fine)
    if (fread(d, 1, h.size, f) != h.size || data_hash(d, h.size) != h.hash) { free(d); *why = "damaged"; return NULL; }
    // the driver's own header (VkPipelineCacheHeaderVersionOne): length, version 1, vendor, device, UUID
    uint32_t w[4];
    if (h.size < 16 + VK_UUID_SIZE) { free(d); *why = "empty"; return NULL; }
    memcpy(w, d, 16);
    if (w[0] < 16 + VK_UUID_SIZE || w[1] != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || w[2] != want.vendor || w[3] != want.device ||
        memcmp(d + 16, want.uuid, VK_UUID_SIZE)) { free(d); *why = "driver header does not match"; return NULL; }
    *size = h.size;
    return d;
}

// A pipeline cache with the data of the file name in the cache folder: empty when there is none or it is no good
// (*why says why), NULL with open_only and no data
static VkPipelineCache pc_open(const char *name, bool load, bool open_only, char *path, size_t npath, size_t *size, const char **why) {
    vk_cache_path(path, npath, name);
    *size = 0;
    void *data = NULL;
    FILE *fp = load ? fopen(path, "rb") : NULL;
    if (fp) {
        *why = NULL;
        data = pc_read(fp, size, why);
        fclose(fp);
    }
    if (!data && open_only) return VK_NULL_HANDLE;
    VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = data ? *size : 0,
                                    .pInitialData = data};
    VkPipelineCache c = VK_NULL_HANDLE;
    VkResult r = vkCreatePipelineCache(g_vk.dev, &pc, NULL, &c);
    if (r != VK_SUCCESS && data) {
        *why = r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_OUT_OF_DEVICE_MEMORY ? PC_NO_MEMORY : "rejected by the driver";
        free(data);
        data = NULL;
        if (open_only) return VK_NULL_HANDLE;
        pc.initialDataSize = 0;
        pc.pInitialData = NULL;
        r = vkCreatePipelineCache(g_vk.dev, &pc, NULL, &c);
    }
    VK_CHECK(r);
    if (!data) *size = 0;
    free(data);
    return c;
}

// For the pre-warm's line (exec.c): what each file was at this start, "14.8 MB" or why it isn't used
static char pc_states[2][64] = {"not read", "not read"};
static void pc_state(bool pre, size_t sz, const char *why) {
    if (sz) snprintf(pc_states[pre], sizeof pc_states[pre], "%.1f MB", sz / 1048576.0);
    else snprintf(pc_states[pre], sizeof pc_states[pre], "%s", why);
}
const char *vk_cache_file_state(bool pre) { return pc_states[pre]; }

// vk_precompiled.bin is only written by the precompilation, so a file that is no good (damaged, cut short, refused by
// the driver) has to be asked for again: vk_precompiled_cache_ok says no, and a plain start precompiles (main.c). Once:
// cache/vk_precompiled_refused.txt names the GPU, driver and build it was made again for. When that one is refused too,
// nothing is made a third time, or each start would take minutes. A file that loads removes it.
static const char *pre_refused;  // why this start's file is no good (NULL: it is used, there is none, or it was made again)
static bool pre_given_up;        // ... and it had been made again already
static void pre_refused_key(char *path, size_t npath, char *key, size_t nkey) {
    PcHeader h;
    pc_header(&h);
    vk_cache_path(path, npath, "vk_precompiled_refused.txt");
    snprintf(key, nkey, "%016llx", (unsigned long long)data_hash(&h, sizeof h));
}
static void pre_refused_check(const char *why) {  // (at load)
    char path[512], key[24], was[24] = "";
    pre_refused_key(path, sizeof path, key, sizeof key);
    if (!why) { remove(path); return; }
    if (why == PC_NO_FILE || why == PC_NO_MEMORY) return;
    pre_refused = why;
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%23s", was) != 1) was[0] = 0;
        fclose(f);
    }
    pre_given_up = !strcmp(was, key);
    if (pre_given_up) LOG("[vk] precompiled shaders: refused again after being made again (%s): not made a third time\n", why);
}

// A file that is whole and that the driver can't read (pre_unread.h): cache/vk_precompiled_unread.txt has the key above
// and "again" for the next start, which takes the file as refused, so it is made again, or "made" once it was
static const char PC_UNREAD[] = "whole, but the driver can't read what is in it";
static bool pre_alone, pre_from_file;  // no other savagewind.exe was open as this start loaded it; it was loaded
static bool pipes_from_file;           // (vk_pipelines.bin, which has the compute shaders)
static PreNote pre_unread_note(void) {
    char path[512], key[24], was[24] = "", is[16] = "";
    pre_refused_key(path, sizeof path, key, sizeof key);
    vk_cache_path(path, sizeof path, "vk_precompiled_unread.txt");
    FILE *f = fopen(path, "r");
    if (!f) return PRE_NOTE_NONE;
    if (fscanf(f, "%23s %15s", was, is) != 2) was[0] = 0;
    fclose(f);
    return strcmp(was, key) ? PRE_NOTE_NONE : !strcmp(is, "made") ? PRE_NOTE_MADE : PRE_NOTE_AGAIN;
}
static void pre_unread_note_set(PreNote note) {
    char path[512], key[24];
    pre_refused_key(path, sizeof path, key, sizeof key);
    vk_cache_path(path, sizeof path, "vk_precompiled_unread.txt");
    if (note == PRE_NOTE_NONE) { remove(path); return; }
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "%s %s\n", key, note == PRE_NOTE_MADE ? "made" : "again"); fclose(f); }
}
// precompile.c: whether what this start makes may not be readable later, another savagewind.exe being open as it started
bool vk_precompiled_shared(void) { return g_vk.nvidia && g_vk.gpl && !pc_off && !pre_alone; }
// exec.c, at the end of a pre-warm: of asked shaders looked up in vk_precompiled.bin, how many it answered itself
void vk_precompiled_answered(int answered, int asked) {
    // (only NVIDIA's driver was seen to do this, and to say where it had a shader from; a file whose setup was stopped
    //  lacks the rest and is asked for again already)
    if (!g_vk.nvidia || !pre_from_file || shader_precompile_status(NULL, NULL, 0) != 1) return;
    const char *what = NULL;
    switch (pre_unread_verdict(answered, asked, pre_alone, pre_unread_note())) {
    case PRE_SAYS_NOTHING: case PRE_READS_NOW: return;
    case PRE_READS: pre_unread_note_set(PRE_NOTE_NONE); return;
    case PRE_ASK_AGAIN: pre_unread_note_set(PRE_NOTE_AGAIN); what = "the next start makes it again"; break;
    case PRE_WAIT: what = "looked at again at a start with no other savagewind.exe open"; break;
    case PRE_GIVE_UP: what = "it was made again for that already, not made a third time"; break;
    }
    LOG("[vk] precompiled shaders: the driver can't read the file, %d of %d answered by it: %s\n", answered, asked, what);
}

static void pre_made_again(void) {  // (vk_precompiled.bin written)
    if (!pre_refused) return;
    char path[512], key[24];
    if (pre_refused == PC_UNREAD) {  // (a note of its own: the one below goes with the first file that loads)
        pre_unread_note_set(PRE_NOTE_MADE);
        pre_refused = NULL;
        return;
    }
    pre_refused_key(path, sizeof path, key, sizeof key);
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "%s %s\n", key, pre_refused); fclose(f); }
    pre_refused = NULL;
}

static void pc_log(const char *what, const char *path, size_t sz, const char *why) {
    if (sz) LOG("[vk] %s: %s, %.1f MB%s%s%s\n", what, path, sz / 1048576.0, why ? " (" : "", why ? why : "", why ? ")" : "");
    else LOG("[vk] %s: starts empty (%s: %s)\n", what, path, why);
}

// MoltenVK makes the Metal library of every shader in the data it is given at once: minutes for a grown cache when
// macOS's own shader cache does not have them (after a macOS update, or a cache from another Mac), the window not up
// yet. There the cache is loaded on a thread of its own: until it is in, pipelines are made without one (the window,
// the start screen; not saved), and the pre-warm waits for it (vk_pipeline_cache_wait).
static _Atomic bool pc_loading;

static void *pc_load_thread(void *arg) {
    (void)arg;
    prof_thread_name("pcache-load");
    char path[512];
    size_t sz;
    const char *why = PC_NO_FILE;
    uint64_t t0 = SDL_GetTicksNS();
    VkPipelineCache c = pc_open("vk_pipelines.bin", true, false, path, sizeof path, &sz, &why);
    __atomic_store_n(&g_vk.pcache, c, __ATOMIC_RELEASE);
    pc_state(false, sz, why);
    atomic_store(&pc_loading, false);
    pc_log("pipeline cache", path, sz, why);
    LOG("[vk] pipeline cache loaded in %.0f ms (on its own thread)\n", (SDL_GetTicksNS() - t0) / 1e6);
    return NULL;
}

// exec.c's pre-warm, before its first pipeline; vk_pipeline_cache_save
void vk_pipeline_cache_wait(void) {
    while (atomic_load(&pc_loading)) SDL_Delay(5);
}

static void pipeline_cache_load(void) {
    pc_off = getenv("SAVAGEWIND_VK_NO_PIPELINE_CACHE") != NULL;
    char path[512];
    size_t sz;
    const char *why = pc_off ? "off (SAVAGEWIND_VK_NO_PIPELINE_CACHE)" : PC_NO_FILE;
    vk_cache_path(path, sizeof path, "vk_pipelines.bin");
    FILE *probe = g_vk.moltenvk && !g_vk.gpl && !pc_off ? fopen(path, "rb") : NULL;
    if (probe) {
        fclose(probe);
        pthread_t t;
        atomic_store(&pc_loading, true);
        if (pthread_create(&t, NULL, pc_load_thread, NULL) == 0) {
            pthread_detach(t);
            pc_saved_at = SDL_GetTicks();
            return;
        }
        atomic_store(&pc_loading, false);
    }
    g_vk.pcache = pc_open("vk_pipelines.bin", !pc_off, false, path, sizeof path, &sz, &why);
    pc_log("pipeline cache", path, sz, why);
    pipes_from_file = sz && !why;
    pc_state(false, sz, why);
    if (!g_vk.gpl || pc_off) pc_state(true, 0, pc_off ? why : "not used without pipeline libraries");
    if (g_vk.gpl && !pc_off) {
        why = PC_NO_FILE;
        // (not with another savagewind.exe open: what is made then is what can't be read later. The note stays)
        pre_alone = !plat_same_program_running();
        bool unread = pre_unread_leave_out(pre_alone, pre_unread_note());
        g_vk.pcache_pre = pc_open("vk_precompiled.bin", !unread, true, path, sizeof path, &sz, &why);
        pre_from_file = g_vk.pcache_pre != VK_NULL_HANDLE;
        if (unread) why = PC_UNREAD;
        if (g_vk.pcache_pre) pc_log("precompiled shaders", path, sz, why);
        else LOG("[vk] precompiled shaders: none (%s: %s)\n", path, why);
        pc_state(true, sz, why);
        if (unread) pre_refused = why;
        else pre_refused_check(g_vk.pcache_pre ? NULL : why);
    }
    pc_saved_at = SDL_GetTicks();
}

// precompile.c: the cache the shader libraries go into (made empty when there is none yet), NULL when they are not
// kept (no graphics pipeline libraries, or SAVAGEWIND_VK_NO_PIPELINE_CACHE)
VkPipelineCache vk_precompiled_cache(void) {
    if (!g_vk.gpl || pc_off) return VK_NULL_HANDLE;
    pthread_mutex_lock(&pc_save_lock);
    if (!g_vk.pcache_pre) {
        VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        VK_CHECK(vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache_pre));
    }
    pthread_mutex_unlock(&pc_save_lock);
    return g_vk.pcache_pre;
}

// precompile.c, after another process filled them (apart_run): this one's caches as the next start would read them. The
// ones there were stay: a pipeline being made may hold them. No pre-warm runs, and the start screen makes none.
bool vk_caches_read_again(void) {
    if (!g_vk.dev || pc_off) return false;
    char path[512];
    size_t sz;
    const char *why = PC_NO_FILE;
    pthread_mutex_lock(&pc_save_lock);
    VkPipelineCache c = pc_open("vk_pipelines.bin", true, true, path, sizeof path, &sz, &why);
    if (c) {
        __atomic_store_n(&g_vk.pcache, c, __ATOMIC_RELEASE);
        atomic_store(&pc_new, 0);
        pipes_from_file = true;
        pc_state(false, sz, NULL);
        pc_log("pipeline cache", path, sz, NULL);
    }
    bool ok = c != VK_NULL_HANDLE;
    why = PC_NO_FILE;
    c = g_vk.gpl ? pc_open("vk_precompiled.bin", true, true, path, sizeof path, &sz, &why) : VK_NULL_HANDLE;
    if (c) {
        __atomic_store_n(&g_vk.pcache_pre, c, __ATOMIC_RELEASE);
        pre_from_file = true;
        pre_refused = NULL;
        pc_state(true, sz, NULL);
        pc_log("precompiled shaders", path, sz, NULL);
    } else if (g_vk.gpl) LOG("[vk] precompiled shaders: none (%s: %s)\n", path, why);
    pthread_mutex_unlock(&pc_save_lock);
    return ok && c;
}

// precompile.c: whether vk_precompiled.bin is there for this GPU, driver and shader translator (its header), and was
// good when this start read it (pre_refused)
bool vk_precompiled_cache_ok(void) {
    if (!g_vk.dev || !g_vk.gpl || pc_off) return true;
    if (pre_refused) return pre_given_up;
    char path[512];
    vk_cache_path(path, sizeof path, "vk_precompiled.bin");
    FILE *f = fopen(path, "rb");
    PcHeader h, want;
    pc_header(&want);
    bool ok = f && fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, want.magic, 8) && h.version == want.version &&
              h.vendor == want.vendor && h.device == want.device && h.driver == want.driver &&
              !memcmp(h.uuid, want.uuid, VK_UUID_SIZE) && !memcmp(h.shaders, want.shaders, sizeof h.shaders) && h.size;
    if (f) fclose(f);
    return ok;
}

bool vk_precompiled_cache_kept(void) {
    return g_vk.dev && g_vk.gpl && !pc_off && pipes_from_file && pre_from_file && !pre_refused && vk_precompiled_cache_ok();
}

// A finished temporary file in place of path, in one step (the old file stays whole until then).
bool vk_replace_file(const char *tmp, const char *path) {
#ifdef _WIN32
    return MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return rename(tmp, path) == 0;
#endif
}
bool vk_replace_file_nowait(const char *tmp, const char *path) {
#ifdef _WIN32
    return MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return rename(tmp, path) == 0;
#endif
}

// exec.c, after each pipeline made: hit = the pipeline cache had it (creation feedback; false when unknown).
void vk_pipeline_cache_note(bool hit) {
    if (hit) return;
    atomic_fetch_add(&pc_new, 1);
    atomic_store(&pc_new_at, SDL_GetTicks());
}

// g_vk.cache_lock: pipelines being made go in shared, the cache's copy alone (above, Intel)
static CacheGate cache_gate = CACHE_GATE_INIT;
#define PC_WAIT_MS 10000
static _Atomic int pc_postponed;
// (testing) SAVAGEWIND_VK_CACHE_SAVE_MS=<n>: the saves along the way every n ms, the lock's test without Intel
static int save_every_ms(void) {
    static int v = -1;
    if (v < 0) v = getenv("SAVAGEWIND_VK_CACHE_SAVE_MS") ? atoi(getenv("SAVAGEWIND_VK_CACHE_SAVE_MS")) : 0;
    return v;
}

// The cache's data into the file name in the cache folder, through a temporary file. wait = false (the saves along
// the way in play): with the gate it is tried for about 2 s, and otherwise the save waits for its next round rather
// than hold the pipelines being made back behind it (false, *size 0). wait = true (setup, the way out): the next ones
// wait until the copy is done, and it gives up when one being made doesn't end in PC_WAIT_MS.
static bool pc_write(VkPipelineCache c, const char *name, size_t *size, bool wait) {
    PcHeader h;
    pc_header(&h);
    size_t sz = 0;
    uint8_t *buf = NULL;
    VkResult r = VK_INCOMPLETE;
    *size = 0;
    bool gated = g_vk.cache_lock;
    if (gated && !cache_gate_copy(&cache_gate, wait ? PC_WAIT_MS : 2000, wait)) {
        atomic_fetch_add(&pc_postponed, 1);
        return false;
    }
    for (int tries = 0; tries < 4 && r == VK_INCOMPLETE; tries++) {  // (pipelines made meanwhile make it grow)
        if (vkGetPipelineCacheData(g_vk.dev, c, &sz, NULL) != VK_SUCCESS || !sz) break;
        sz += sz / 16;
        free(buf);
        buf = malloc(sizeof h + sz);
        if (!buf) break;
        r = vkGetPipelineCacheData(g_vk.dev, c, &sz, buf + sizeof h);
    }
    if (gated) cache_gate_copied(&cache_gate);
    char path[512], tmp[540];
    vk_cache_path(path, sizeof path, name);
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
    bool ok = r == VK_SUCCESS && buf;
    if (ok) {
        h.size = sz;
        h.hash = data_hash(buf + sizeof h, sz);
        memcpy(buf, &h, sizeof h);
        FILE *f = fopen(tmp, "wb");
        ok = f && fwrite(buf, 1, sizeof h + sz, f) == sizeof h + sz;
        if (f && fclose(f)) ok = false;
        if (!ok || !vk_replace_file(tmp, path)) { ok = false; remove(tmp); }
    }
    free(buf);
    *size = sz;
    return ok;
}

static void pipeline_cache_save(bool wait) {
    vk_pipeline_cache_wait();  // (at exit: not the device torn down under the load)
    if (pc_off || !g_vk.pcache) return;
    pthread_mutex_lock(&pc_save_lock);
    int news = atomic_exchange(&pc_new, 0);
    if (!news) { pthread_mutex_unlock(&pc_save_lock); return; }
    uint64_t t0 = SDL_GetTicksNS();
    int postponed = atomic_load(&pc_postponed);
    size_t sz;
    bool ok = pc_write(g_vk.pcache, "vk_pipelines.bin", &sz, wait);
    if (!ok) atomic_fetch_add(&pc_new, news);  // (try again later)
    pc_saved_at = SDL_GetTicks();
    if (!ok && atomic_load(&pc_postponed) != postponed) {
        static int n;
        if (n++ < 5) LOG("[vk] pipeline cache save postponed: pipelines are being made (%d so far)\n", atomic_load(&pc_postponed));
    } else if (!save_every_ms() || !ok)
        LOG("[vk] pipeline cache %s: %.1f MB, %d new pipelines, %.0f ms\n", ok ? "saved" : "NOT saved", sz / 1048576.0, news,
            (SDL_GetTicksNS() - t0) / 1e6);
    pthread_mutex_unlock(&pc_save_lock);
}
void vk_pipeline_cache_save(void) { pipeline_cache_save(true); }
static void vk_pipeline_cache_save_try(void) { pipeline_cache_save(false); }  // (the saves along the way in play)

// exec.c, after each library made in the precompiled shaders' cache: hit = it had it
static _Atomic int pre_new, pre_compiled;
void vk_precompiled_cache_note(bool hit) {
    if (!hit) atomic_fetch_add(&pre_new, 1), atomic_fetch_add(&pre_compiled, 1);
}
int vk_precompiled_compiled(void) { return atomic_load(&pre_compiled); }

// precompile.c, along the way and at its end (not written again when nothing in it is new)
bool vk_precompiled_cache_save(void) {
    if (pc_off || !g_vk.pcache_pre) return false;
    int news = atomic_exchange(&pre_new, 0);
    if (!news && vk_precompiled_cache_ok()) return true;
    pthread_mutex_lock(&pc_save_lock);
    uint64_t t0 = SDL_GetTicksNS();
    int postponed = atomic_load(&pc_postponed);
    size_t sz;
    bool ok = pc_write(g_vk.pcache_pre, "vk_precompiled.bin", &sz, true);
    if (ok) pre_made_again();
    if (!ok && atomic_load(&pc_postponed) != postponed) atomic_fetch_add(&pre_new, news ? news : 1);  // (its next round)
    else if (!save_every_ms() || !ok)
        LOG("[vk] precompiled shaders %s: %.1f MB, %.0f ms\n", ok ? "saved" : "NOT saved", sz / 1048576.0, (SDL_GetTicksNS() - t0) / 1e6);
    pthread_mutex_unlock(&pc_save_lock);
    return ok;
}
int vk_cache_save_every_ms(void) { return save_every_ms(); }

// The whole cache is written each time (13 MB on NVIDIA, 160 on an Intel Iris Xe), so along the way in play it is only for
// a lot of new pipelines (PC_SAVE_MANY: half a minute apart, two minutes while they keep coming) or for a few after
// PC_SAVE_MS. On the way out it is always written: a crash loses the last few, which are made again. It went out every
// 30 s for one new pipeline: 12 times in 55 minutes there, a second each and once 200 (#1644), 61 times in another log.
#define PC_SAVE_MANY 200
#define PC_SAVE_MS (10 * 60000)
static void *pc_saver(void *arg) {
    (void)arg;
    for (;;) {
        SDL_Delay(save_every_ms() > 0 ? (Uint32)save_every_ms() : 1000);
        extern void vk_pso_flush(void);
        vk_pso_flush();  // (exec.c: the pipeline list's new records)
        extern void vk_keylog_flush(void);
        vk_keylog_flush();  // (shaders.c: the shader key log's)
        int news = atomic_load(&pc_new);
        if (!news) continue;
        uint64_t now = SDL_GetTicks(), quiet = now - atomic_load(&pc_new_at), since = now - pc_saved_at;
        bool due = quiet >= 3000 ? since >= (news >= PC_SAVE_MANY ? 30000 : PC_SAVE_MS) : news >= PC_SAVE_MANY && since >= 120000;
        if (due || save_every_ms() > 0) vk_pipeline_cache_save_try();
    }
    return NULL;
}

// ================================================================== swapchain
// The present mode of Video > VSync (settings.h VSYNC_*): On FIFO, Fast MAILBOX, Adaptive FIFO_RELAXED, Off
// IMMEDIATE. SAVAGEWIND_VK_PRESENT=fifo|mailbox|relaxed|immediate overrides it (tests). Fast is the default: the
// runtime paces the frames itself (runtime/hle/framepace.c), and with FIFO a compositor that slows down (window
// captured, covered, busy) slows the game with it (4-21 fps with the GPU mostly idle, before the present thread).
// With G-SYNC / FreeSync, On is the one that lets the display follow the game without tearing (framepace.c keeps the
// frame rate at most the refresh rate; SAVAGEWIND_VSYNC_MARGIN=1 a little under it).
static VkPresentModeKHR wanted_present_mode(void) {
    static const VkPresentModeKHR by_vsync[VSYNC_COUNT] = {
        VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR,
        VK_PRESENT_MODE_IMMEDIATE_KHR};
    const char *e = getenv("SAVAGEWIND_VK_PRESENT");
    if (e && *e)
        return !strcmp(e, "mailbox")     ? VK_PRESENT_MODE_MAILBOX_KHR
             : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR
             : !strcmp(e, "relaxed")   ? VK_PRESENT_MODE_FIFO_RELAXED_KHR
                                       : VK_PRESENT_MODE_FIFO_KHR;
    int v = g_settings.vsync;
    return by_vsync[v >= 0 && v < VSYNC_COUNT ? v : VSYNC_DEFAULT];
}

static const char *present_mode_name(VkPresentModeKHR m) {
    return m == VK_PRESENT_MODE_FIFO_KHR ? "fifo" : m == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox"
         : m == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? "fifo relaxed" : m == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate"
         : "other";
}

// The swapchain's present mode is IMMEDIATE: pictures go out at once, not at a refresh. VSync Off where the surface
// has no IMMEDIATE (Gamescope on a Steam Deck: mailbox, fifo) still shows each picture at a refresh, and the frame
// rate is paced to the refresh rate as for Fast (framepace.c on_refresh, #1588).
static bool g_present_tears;
bool vk_present_tears(void) { return g_present_tears; }

// The wanted mode, or what comes closest on this surface: Adaptive -> On, Off -> Fast (no waiting either), Fast -> On
// or Immediate (surfaces without mailbox — Intel's have fifo and immediate — must not land on FIFO: it would queue
// every present on the display's refresh and fight framepace's own pacing; 120 on a 160 Hz display then judders,
// one long wait every few seconds). *have: the surface's modes, for the log.
static VkPresentModeKHR present_mode(char *have, size_t cap) {
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, NULL);
    VkPresentModeKHR m[16];
    if (n > 16) n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, m);
    size_t k = 0;
    have[0] = 0;
    for (uint32_t i = 0; i < n && k < cap; i++)
        k += (size_t)snprintf(have + k, cap - k, "%s%s", i ? ", " : "", present_mode_name(m[i]));
    // (VkPresentModeKHR is an enum whose IMMEDIATE is 0: the terminator cannot be 0)
    static const VkPresentModeKHR NONE = (VkPresentModeKHR)-1;
    static const VkPresentModeKHR pref[VSYNC_COUNT][3] = {
        {VK_PRESENT_MODE_FIFO_KHR, NONE, NONE},                               // on
        {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR, NONE},   // fast: nothing queued behind vsync
        {VK_PRESENT_MODE_FIFO_RELAXED_KHR, VK_PRESENT_MODE_FIFO_KHR, NONE},   // adaptive -> on
        {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR, NONE}};  // off -> fast
    const char *env = getenv("SAVAGEWIND_VK_PRESENT");
    VkPresentModeKHR forced = wanted_present_mode();
    const VkPresentModeKHR one_shot[2] = {forced, NONE};  // the env override is a single mode, FIFO behind it
    int v = g_settings.vsync;
    const VkPresentModeKHR *ladder = (env && *env) ? one_shot : pref[v >= 0 && v < VSYNC_COUNT ? v : VSYNC_DEFAULT];
    // MoltenVK (macOS) has FIFO and IMMEDIATE only: Fast fell to IMMEDIATE, no sync at all - frames shown off the
    // display's beat (judder, the default setting). There Fast is FIFO with the fewest images instead (swapchain_make):
    // in sync, and as little queued behind it as the surface allows.
    static const VkPresentModeKHR mvk_fast[3] = {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_KHR, NONE};
    if (!(env && *env) && g_vk.moltenvk && v == VSYNC_FAST) ladder = mvk_fast;
    for (int j = 0; ladder[j] != NONE; j++)
        for (uint32_t i = 0; i < n; i++)
            if (m[i] == ladder[j]) return ladder[j];
    return VK_PRESENT_MODE_FIFO_KHR;  // the one every surface has
}

// ================================================================== HDR (Video > HDR)
// While the display is in HDR (Windows HDR, or the Wayland compositor's HDR), the desktop is composed in HDR and an
// SDR swapchain is shown as SDR content: dim, with dull
// colours, on many displays (issue #95). So while it is on for the window's display (SDL's HDR state of the window) or
// Video > HDR is On, the swapchain is HDR10 (BT.2020 primaries, PQ): everything is still drawn into 8-bit images as
// before (g_vk.sc_images are those then), and vk_frame_end writes the frame into the swapchain image in one pass:
// sRGB-encoded to linear (gamma 2.2, as SDR displays show it; SAVAGEWIND_HDR_SRGB=1: the piecewise sRGB curve), BT.709
// to BT.2020, scaled to SDR white (the brightness Windows gives SDR content on that display, which SDL reports;
// hdr_paper_white in the ini fixes it), PQ-encoded. Off, or where the display can't take it: SDR as before.
static bool g_hdr;                    // the swapchain is HDR10
static bool hdr_failed;               // HDR was wanted when it was made, but the display has no HDR10 format
static float g_hdr_white = 200;       // nits SDR white is shown at
static VkFormat hdr_format;
static VkImage hdr_sc_images[8];      // the swapchain's own images while g_hdr
static VkImageView hdr_sc_views[8];
static VmaAllocation hdr_mem[8];      // g_vk.sc_images' memory while g_hdr
static uint32_t hdr_count;
// The game's float picture (linear, HUD included) for an HDR frame, and the passes that turn it into PQ code values on
// the HDR10 swapchain. The game's 8-bit present image is still made (g_vk.sc_images): the overlay menu is drawn there
// and composed after the picture; its white is the HUD/menu white (hdr_ui_nits).
static VkImage hdr_game_images[8];
static VkImageView hdr_game_views[8];
static VmaAllocation hdr_game_mem[8];
static uint32_t hdr_game_count;
static VkSampler hdr_pres_sampler;
static VkDescriptorSetLayout hdr_pres_dsl, hdr_ui_dsl;
static VkPipelineLayout hdr_pq_layout, hdr_ui_layout;
static VkPipeline hdr_pq_pipe, hdr_ui_pipe;
static VkPipeline hdr_fg_enc_pipe, hdr_fg_dec_pipe;
static VkFormat hdr_pres_fmt;
static VkDescriptorSetLayout hdr_dsl;
static VkPipelineLayout hdr_layout;
static VkPipeline hdr_pipe;
static VkDescriptorPool hdr_pool;
static VkDescriptorSet hdr_sets[8];

static VkSurfaceFormatKHR *query_surface_formats(uint32_t *out_n) {
    *out_n = 0;
    if (!g_vk.phys || !g_vk.surface) return NULL;
    uint32_t nf = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, NULL) != VK_SUCCESS || !nf) return NULL;
    VkSurfaceFormatKHR *fmts = calloc(nf, sizeof *fmts);
    if (!fmts) return NULL;
    VkResult r = vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        free(fmts);
        return NULL;
    }
    *out_n = nf;
    return fmts;
}

#ifdef __linux__
static bool surface_has_hdr10_format(void) {
    uint32_t nf = 0;
    VkSurfaceFormatKHR *fmts = query_surface_formats(&nf);
    if (!fmts) return false;
    VkSurfaceFormatKHR cands[2];
    bool found = hdr_collect_swapchain_formats(fmts, nf, cands) > 0;
    free(fmts);
    return found;
}
#endif

// The Windows HDR calibration profile read at startup, for the peak setting's description.
#ifdef _WIN32
static char g_hdr_icc_profile[256];
static int g_hdr_icc_peak;
static atomic_int g_hdr_icc_done;
#endif
const char *vk_hdr_icc_description(void) {
#ifdef _WIN32
    static char desc[512];
    if (!atomic_load_explicit(&g_hdr_icc_done, memory_order_acquire))
        return "Windows HDR calibration profile: not read yet.";
    if (g_hdr_icc_peak >= 80 && g_hdr_icc_profile[0])
        snprintf(desc, sizeof desc, "Windows HDR calibration profile: %s, %d nits.", g_hdr_icc_profile,
                 g_hdr_icc_peak);
    else
        snprintf(desc, sizeof desc, "No Windows HDR calibration profile found; peak defaults to 1000 nits.");
    return desc;
#elif defined(__linux__)
    static char desc[512];
    if (g_hdr_display && g_hdr_headroom > 1.0f) {
        int peak = (int)lroundf(g_hdr_headroom * 203.0f);
        snprintf(desc, sizeof desc,
                 "Display HDR headroom %.2f: %d nits (headroom times 203, the HDR10 reference white). A saved peak is kept.",
                 g_hdr_headroom, peak);
    } else if (g_gamescope_session) {
        if (!g_hdr && g_gamescope_wsi_status == HDR_GS_WSI_UNSET)
            snprintf(desc, sizeof desc,
                     "Gamescope session: set ENABLE_GAMESCOPE_WSI=1 to enable HDR10. 1000 nits is used until the peak is set.");
        else if (!g_hdr && (g_gamescope_wsi_status == HDR_GS_WSI_DISABLED ||
                            g_gamescope_wsi_status == HDR_GS_WSI_DISABLED_BY_FLAG))
            snprintf(desc, sizeof desc,
                     "Gamescope session: Gamescope WSI is disabled (ENABLE_GAMESCOPE_WSI=1 is needed for HDR10). 1000 nits is used until the peak is set.");
        else
            snprintf(desc, sizeof desc,
                     "Gamescope session: display peak is not reported here. 1000 nits is used until you set the peak manually.");
    } else if (g_video_driver[0] && strcmp(g_video_driver, "wayland") != 0) {
        snprintf(desc, sizeof desc,
                 "HDR10 needs a Wayland or Gamescope session (%s has none). 1000 nits is used until the peak is set.",
                 g_video_driver);
    } else {
        snprintf(desc, sizeof desc,
                 "No display HDR headroom yet. 1000 nits is used until the compositor reports it, or set the peak manually.");
    }
    return desc;
#else
    return "No display HDR information on this platform; set the peak manually.";
#endif
}

// Video > HDR as it stands now: whether the swapchain should be HDR10, and SDR white's nits
static bool hdr_wanted(float *white) {
    SDL_PropertiesID p = SDL_GetWindowProperties(window);
    bool display_hdr = SDL_GetBooleanProperty(p, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false);
    g_hdr_display = display_hdr;
    g_hdr_headroom = SDL_GetFloatProperty(p, SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 0);
    bool on = display_hdr;
    float w = SDL_GetFloatProperty(p, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 0) * 80;  // (scRGB: 1.0 is 80 nits)
#ifdef __APPLE__
    // macOS: SDL calls a window HDR whenever its display has EDR headroom, which SDR panels have too below full
    // brightness (a MacBook Air: "HDR10 output" on an SDR screen, every frame converted to PQ for nothing). So Auto is
    // SDR there; Video > HDR On turns it on (XDR displays). Its white level of 1.0 is "unknown", as on Wayland below.
    if (g_settings.hdr == HDR_AUTO) on = false;
    if (w <= 80) w = 0;
#endif
    if (g_settings.hdr == HDR_ON) on = true;
    if (g_settings.hdr == HDR_OFF) on = false;
#ifdef __linux__
    // On Wayland SDL reports exactly 1.0 when the compositor gives no SDR white level (the frog protocol, or an 80 nit
    // reference): that is "unknown", not an SDR white of 80 nits, which came out dim and washed out (KWin, #369). On
    // Windows 1.0 is the real lowest setting of the SDR content brightness slider.
    if (w <= 80) w = 0;
    bool sdl_hdr_known = SDL_HasProperty(p, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN) || g_hdr_headroom > 0.0f;
    bool surface_hdr10 = false;
    if (hdr_linux_should_probe_surface(g_video_driver, g_gamescope_session, display_hdr, sdl_hdr_known, g_cs_ext)) {
        int cached = atomic_load_explicit(&g_gamescope_hdr, memory_order_acquire);
        if (cached < 0 && g_vk.phys && g_vk.surface) {
            cached = surface_has_hdr10_format() ? 1 : 0;
            atomic_store_explicit(&g_gamescope_hdr, cached, memory_order_release);
        }
        surface_hdr10 = cached > 0;
    }
    HdrLinuxDecision dec = hdr_linux_session_decide(g_settings.hdr, HDR_AUTO, HDR_ON, HDR_OFF, g_video_driver,
                                                    g_gamescope_session, display_hdr, surface_hdr10, g_cs_ext);
    display_hdr = dec.display_hdr;
    g_hdr_display = dec.display_hdr;
    on = dec.want_hdr;
    {
        static int logged;
        if (!logged++) {
            SDL_DisplayID display = SDL_GetDisplayForWindow(window);
            bool display_level = false;
            if (display) {
                SDL_PropertiesID dp = SDL_GetDisplayProperties(display);
                display_level = SDL_GetBooleanProperty(dp, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
            }
            if (g_gamescope_session) {
                LOG("[hdr] session %s (gamescope), window HDR %s, display HDR %s, headroom %.2f, colorspace extension %s, "
                    "gamescope HDR10 format %s, ENABLE_GAMESCOPE_WSI %s\n",
                    g_video_driver[0] ? g_video_driver : "unknown", display_hdr ? "on" : "off", display_level ? "on" : "off",
                    g_hdr_headroom, g_cs_ext ? "yes" : "no", surface_hdr10 ? "yes" : "no",
                    hdr_linux_gamescope_wsi_name(g_gamescope_wsi_status));
                if (!surface_hdr10 && g_settings.hdr != HDR_OFF && g_gamescope_wsi_status == HDR_GS_WSI_UNSET)
                    LOG("[hdr] gamescope session: ENABLE_GAMESCOPE_WSI is not set (set ENABLE_GAMESCOPE_WSI=1 so "
                        "Gamescope's WSI layer can expose HDR10)\n");
            } else {
                LOG("[hdr] session %s, window HDR %s, display HDR %s, headroom %.2f, colorspace extension %s\n",
                    g_video_driver[0] ? g_video_driver : "unknown", display_hdr ? "on" : "off", display_level ? "on" : "off",
                    g_hdr_headroom, g_cs_ext ? "yes" : "no");
            }
        }
    }
    // HDR10 requires either a Wayland session or Gamescope's WSI layer. Plain X11 has no HDR10 swapchain.
    if (dec.blocked_x11) {
        static int logged;
        if (!logged++) LOG("[hdr] %s session: HDR10 is not available (Wayland or Gamescope only), SDR\n", g_video_driver);
    } else if (g_settings.hdr_peak_nits <= 0 && display_hdr && g_hdr_headroom > 1.0f) {
        // A saved peak is left alone. 0 is "not set yet", including a headroom that arrives after the first frame.
        int peak = (int)lroundf(g_hdr_headroom * 203.0f);
        if (peak < 80) peak = 80;
        if (peak > 10000) peak = 10000;
        g_settings.hdr_peak_nits = peak;
        settings_save();
        hdr_look_init_peak();
        LOG("[hdr] peak brightness set to %d nits (display headroom %.2f x 203)\n", peak, g_hdr_headroom);
    }
#endif
#ifdef _WIN32
    // Read the display's ICC peak once at startup. It is the first-run value of the peak setting (or 1000 nits if
    // there is no profile) and is always shown in the setting's description.
    static atomic_int icc_done;
    if (!atomic_exchange_explicit(&icc_done, 1, memory_order_acq_rel)) {
        void *hwnd = SDL_GetPointerProperty(p, SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
        char profile[256] = "";
        int peak = plat_hdr_peak_nits(hwnd, profile, sizeof profile);
        if (peak >= 80) {
            g_hdr_icc_peak = peak;
            snprintf(g_hdr_icc_profile, sizeof g_hdr_icc_profile, "%s", profile[0] ? profile : "unknown");
            LOG("[hdr] Windows HDR calibration profile: \"%s\", %d nits\n", g_hdr_icc_profile, peak);
        } else {
            LOG("[hdr] no Windows HDR calibration profile found\n");
        }
        atomic_store_explicit(&g_hdr_icc_done, 1, memory_order_release);
        if (g_settings.hdr_peak_nits <= 0) {  // (a fresh config, or an old 0 from before this was first filled)
            g_settings.hdr_peak_nits = peak >= 80 ? peak : 1000;
            settings_save();
            LOG("[hdr] peak brightness set to %d nits (%s)\n", g_settings.hdr_peak_nits,
                peak >= 80 ? "from the ICC profile" : "no ICC profile");
        }
        hdr_look_init_peak();  // (default preset slots: now that the peak is known, keep it in them)
    }
#endif
    *white = g_settings.hdr_ui_nits >= 80 ? (float)g_settings.hdr_ui_nits
             : g_settings.hdr_game_nits   ? (float)g_settings.hdr_game_nits
             : g_settings.hdr_white       ? (float)g_settings.hdr_white
                                          : w >= 80 ? w : 200;
    return on && g_cs_ext;
}

static int fg_mode(void);
// The game's HDR picture: an HDR10 swapchain. With frame generation too: its frames are made from it in PQ and come
// back to float (exec.c vk_fg_generate)
bool vk_hdr_game_enabled(void) { return g_hdr; }
bool vk_hdr_output(void) { return g_hdr; }  // (the swapchain is HDR10, frame generation or not)
const char *vk_hdr_output_name(void) { return g_hdr ? "HDR10" : "SDR"; }
bool vk_hdr_targets_wanted(void) {  // (hdr.c: the final linear 10-bit image as RGBA16F)
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_HDR_RT8") ? atoi(getenv("SAVAGEWIND_HDR_RT8")) != 0 : 0;  // (testing: the old 10-bit targets)
    if (off || !window) return false;
    float white;
    return hdr_wanted(&white);  // (On, or Automatic while the display is in HDR; otherwise the SDR path is unchanged)
}

bool vk_fg_alpha_wanted(void) {  // (exec.c fg_before_draw: that image's alpha keeps the HUD's opacity, 10-bit has 2 bits of it)
    static int est = -1;
    if (est < 0) est = getenv("SAVAGEWIND_DLSSG_UI_EST") != NULL;  // (A/B: the opacity estimated from the two images)
    return !est && window && fg_mode() == FG_DLSS;
}

static void hdr_metadata_send(VkSwapchainKHR sc) {
    if (!g_vk.hdr_metadata || !sc) return;
    PFN_vkSetHdrMetadataEXT set = (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr(g_vk.dev, "vkSetHdrMetadataEXT");
    if (!set) return;
    float peak, game, ui;
    vk_hdr_nits(&peak, &game, &ui);
    VkHdrMetadataEXT m = {.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT,
                          .displayPrimaryRed = {0.708f, 0.292f}, .displayPrimaryGreen = {0.170f, 0.797f},
                          .displayPrimaryBlue = {0.131f, 0.046f}, .whitePoint = {0.3127f, 0.3290f},
                          .maxLuminance = peak, .minLuminance = 0.0f, .maxContentLightLevel = peak,
                          .maxFrameAverageLightLevel = game};
    set(g_vk.dev, 1, &sc, &m);
}

// Presets and the peak/game sliders are live, so the HDR metadata has to follow them: re-send it when the values
// change (a display or compositor that honors MaxCLL would otherwise tone-map against the old peak).
static void hdr_metadata_tick(VkSwapchainKHR sc) {
    if (!g_hdr || !g_vk.hdr_metadata || !sc) return;
    static VkSwapchainKHR last_sc = VK_NULL_HANDLE;
    static float last_peak = -1.0f, last_game = -1.0f;
    float peak, game, ui;
    vk_hdr_nits(&peak, &game, &ui);
    if (sc == last_sc && peak == last_peak && game == last_game) return;
    last_sc = sc, last_peak = peak, last_game = game;
    hdr_metadata_send(sc);
}

static const char k_hdr_vs[] =
    "#version 450\n"
    "void main() { vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
static const char k_hdr_fs[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(push_constant) uniform P { float white; float srgb; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "    vec3 c = clamp(texelFetch(src, ivec2(gl_FragCoord.xy), 0).rgb, 0.0, 1.0);\n"
    "    vec3 l = pc.srgb > 0.5 ? mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c)) : pow(c, vec3(2.2));\n"
    "    const mat3 to2020 = mat3(0.6274, 0.0691, 0.0164, 0.3293, 0.9195, 0.0880, 0.0433, 0.0114, 0.8956);\n"
    "    vec3 y = pow(clamp(to2020 * l * (pc.white / 10000.0), 0.0, 1.0), vec3(0.1593017578125));\n"
    "    o = vec4(pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375)), 1.0);\n"
    "}\n";

static bool hdr_pipeline(VkFormat fmt) {
    if (hdr_pipe && fmt == hdr_format) return true;
    if (hdr_pipe) vkDestroyPipeline(g_vk.dev, hdr_pipe, NULL), hdr_pipe = VK_NULL_HANDLE;
    if (!hdr_dsl) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1,
                                              .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &di, NULL, &hdr_dsl));
        VkPushConstantRange pr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8};
        VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &hdr_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &li, NULL, &hdr_layout));
        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8};
        VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8,
                                         .poolSizeCount = 1, .pPoolSizes = &ps};
        VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &pi, NULL, &hdr_pool));
        VkDescriptorSetLayout l8[8] = {hdr_dsl, hdr_dsl, hdr_dsl, hdr_dsl, hdr_dsl, hdr_dsl, hdr_dsl, hdr_dsl};
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = hdr_pool,
                                          .descriptorSetCount = 8, .pSetLayouts = l8};
        VK_CHECK(vkAllocateDescriptorSets(g_vk.dev, &ai, hdr_sets));
    }
    VkShaderModule vs = vk_compile_glsl(k_hdr_vs, STAGE_VERTEX, "hdr.vert"), fs = vk_compile_glsl(k_hdr_fs, STAGE_FRAGMENT, "hdr.frag");
    if (vs && fs) {
        VkPipelineShaderStageCreateInfo st[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xF};
        VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                  .attachmentCount = 1, .pAttachments = &ba};
        VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2,
                                               .pDynamicStates = dyn};
        VkPipelineRenderingCreateInfo rc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                            .pColorAttachmentFormats = &fmt};
        VkGraphicsPipelineCreateInfo gi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rc, .stageCount = 2,
                                           .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                           .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                           .pColorBlendState = &cb, .pDynamicState = &ds, .layout = hdr_layout};
        if (vk_create_graphics_pipelines(VK_NULL_HANDLE, 1, &gi, &hdr_pipe) != VK_SUCCESS) hdr_pipe = VK_NULL_HANDLE;
    }
    if (vs) vkDestroyShaderModule(g_vk.dev, vs, NULL);
    if (fs) vkDestroyShaderModule(g_vk.dev, fs, NULL);
    hdr_format = fmt;
    if (!hdr_pipe) LOG("[vk] HDR output pass unavailable: SDR\n");
    return hdr_pipe != VK_NULL_HANDLE;
}

// The 8-bit images drawn into while the swapchain is HDR10 (and their views), gone with the swapchain they served
static void hdr_release(void) {
    for (uint32_t i = 0; i < hdr_count; i++) {
        vkDestroyImageView(g_vk.dev, hdr_sc_views[i], NULL);
        vmaDestroyImage(g_vk.vma, g_vk.sc_images[i], hdr_mem[i]);
    }
    for (uint32_t i = 0; i < hdr_game_count; i++) {
        vkDestroyImageView(g_vk.dev, hdr_game_views[i], NULL);
        vmaDestroyImage(g_vk.vma, hdr_game_images[i], hdr_game_mem[i]);
    }
    hdr_count = hdr_game_count = 0;
}

static void hdr_make_images(uint32_t n, VkExtent2D ext) {
    for (uint32_t i = 0; i < n; i++) {
        hdr_sc_images[i] = g_vk.sc_images[i];  // (the swapchain's)
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = hdr_sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = hdr_format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &hdr_sc_views[i]));
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {ext.width, ext.height, 1}, .mipLevels = 1,
                                .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &g_vk.sc_images[i], &hdr_mem[i], NULL));
        // The game's float picture for an HDR frame: linear, at the window's size.
        VkImageCreateInfo gi = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {ext.width, ext.height, 1},
                                .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VK_CHECK(vmaCreateImage(g_vk.vma, &gi, &ai, &hdr_game_images[i], &hdr_game_mem[i], NULL));
        VkImageViewCreateInfo gv = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = hdr_game_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &gv, NULL, &hdr_game_views[i]));
    }
    hdr_count = hdr_game_count = n;
}

// The window gave no swapchain: call failed with r. An AMD driver answered VK_ERROR_UNKNOWN to the surface's
// capabilities as the window came back from minimised, 44 minutes into a game, and that closed it (#1923). So the frame
// is left out and the next one tries again (frame_begin: no swapchain), with a new surface when this one is lost or
// goes on failing. At the start, before the first swapchain, and with the GPU lost or out of memory, it is still fatal.
static bool swapchain_made;
static void swapchain_failed(const char *call, VkResult r) {
    if (!swapchain_made || r == VK_ERROR_DEVICE_LOST || r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) {
        LOG("[vk] %s\n", call);
        VK_CHECK(r);
    }
    static unsigned failed;
    failed++;
    bool say = failed <= 5 || failed % 600 == 0;
    if (say) LOG("[vk] %s failed: %d (%u times): frame left out, tried again\n", call, (int)r, failed);
    // (the old swapchain goes too: vkCreateSwapchainKHR retires it even when it fails, and it keeps the surface in use)
    vk_reflex_swapchain(VK_NULL_HANDLE, false);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    g_vk.sc_count = 0;
    hdr_release();
    if (g_vk.swapchain) vkDestroySwapchainKHR(g_vk.dev, g_vk.swapchain, NULL);
    g_vk.swapchain = VK_NULL_HANDLE;
    if (r != VK_ERROR_SURFACE_LOST_KHR && failed % 3) return;
    VkSurfaceKHR made = VK_NULL_HANDLE;
    vkDestroySurfaceKHR(g_vk.inst, g_vk.surface, NULL);  // (a window has one at a time)
    if (!SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &made)) made = VK_NULL_HANDLE;
    g_vk.surface = made;
    if (say) LOG("[vk] window surface made again%s%s\n", made ? "" : ": ", made ? "" : SDL_GetError());
}

static void create_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    VkResult cr = g_vk.surface ? vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps) : VK_ERROR_SURFACE_LOST_KHR;
    if (cr != VK_SUCCESS) { swapchain_failed("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", cr); return; }
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)w, (uint32_t)h};
    if (!ext.width || !ext.height) return;  // minimised
    uint32_t nf = 0;
    VkSurfaceFormatKHR *fmts = query_surface_formats(&nf);
    if (!fmts || !nf) {
        free(fmts);
        swapchain_failed("vkGetPhysicalDeviceSurfaceFormatsKHR (no formats)", VK_ERROR_UNKNOWN);
        return;
    }
    // scanout shows the bytes the game wrote (see the raw views in the present pass): a UNORM swapchain like Metal's
    VkSurfaceFormatKHR sdr_sf = fmts[0];
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            sdr_sf = fmts[i];
            break;
        }
    VkSurfaceFormatKHR draw = sdr_sf;  // what the frame is drawn into (the swapchain's format, or the 8-bit images' in HDR)
    bool hdr = hdr_wanted(&g_hdr_white), hdr_found = false;
    VkSurfaceFormatKHR hdr_cands[2];
    uint32_t n_hdr_cands = hdr ? hdr_collect_swapchain_formats(fmts, nf, hdr_cands) : 0;
    free(fmts);
    // (+1, and one for each of frame generation's queued frames: present_wait_room; DLSS makes up to 3)
    uint32_t count = caps.minImageCount + 1 + (uint32_t)(vk_dlssg_max_mult() - 1);
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;
    VkSwapchainKHR old = g_vk.swapchain;
    char modes[128];
    VkPresentModeKHR mode = present_mode(modes, sizeof modes);
    g_present_tears = mode == VK_PRESENT_MODE_IMMEDIATE_KHR;
    // (MoltenVK, Fast as FIFO: the surface's fewest images - less input delay - unless frame generation queues a pair)
    if (g_vk.moltenvk && mode == VK_PRESENT_MODE_FIFO_KHR && g_settings.vsync == VSYNC_FAST && !g_settings.frame_gen &&
        !getenv("SAVAGEWIND_VK_PRESENT"))
        count = caps.minImageCount;
    VkImageUsageFlags opt_usage = (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) & caps.supportedUsageFlags;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | opt_usage;
    VkCompositeAlphaFlagBitsKHR alpha =
        (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)         ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
      : (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)        ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR
      : (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) ? VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR
                                                                                   : VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_vk.surface, .minImageCount = count,
        .imageFormat = sdr_sf.format, .imageColorSpace = sdr_sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = usage, .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = alpha, .presentMode = mode, .clipped = VK_TRUE, .oldSwapchain = old};
    // (what decides whether the display can follow the game: the window, the mode, the display's refresh rate)
    SDL_WindowFlags wf = SDL_GetWindowFlags(window);
    const char *kind = !(wf & SDL_WINDOW_FULLSCREEN)   ? "window"
                     : SDL_GetWindowFullscreenMode(window) ? "exclusive fullscreen (its own display mode)"
                                                          : "borderless fullscreen (the desktop's mode)";
    LOG("[vk] swapchain %ux%u, %u images, present mode %s (VSync %s; surface has %s), %s, display %.2f Hz\n",
        ext.width, ext.height, count, present_mode_name(mode), present_mode_name(wanted_present_mode()), modes, kind,
        winsize_refresh_rate());
    // NVIDIA Reflex, or its reports (reflex.c): the swapchain made for them; Off chains nothing
    bool latency = vk_reflex_latency_wanted();
#ifdef VK_NV_low_latency2
    VkSwapchainLatencyCreateInfoNV lci = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV, .latencyModeEnable = VK_TRUE};
    if (latency) ci.pNext = &lci;
#endif
#ifdef _WIN32
    // AMD's driver takes the screen for itself under any window that fills it, borderless too: the Start menu opened
    // behind the game, out of sight. Not when the player has the display switched for the game.
    FullScreenExclusiveInfo fse = {.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT, .pNext = (void *)ci.pNext,
                                   .fullScreenExclusive = 2};  // (VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT)
    if (g_fse_control && !SDL_GetWindowFullscreenMode(window)) ci.pNext = &fse;
#endif
    vk_reflex_swapchain(VK_NULL_HANDLE, false);
    VkSwapchainKHR new_sc = VK_NULL_HANDLE;
    bool hdr_refused = false;
    for (uint32_t i = 0; i < n_hdr_cands; i++) {
        if (!hdr_pipeline(hdr_cands[i].format)) continue;
        ci.imageFormat = hdr_cands[i].format;
        ci.imageColorSpace = hdr_cands[i].colorSpace;
        ci.oldSwapchain = old;
        VkResult r = vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &new_sc);
        if (r == VK_SUCCESS) {
            hdr_found = true;
            break;
        }
        hdr_refused = true;
        LOG("[hdr] HDR10 swapchain format %d refused (%d); trying fallback\n", (int)hdr_cands[i].format, (int)r);
        // Vulkan retires oldSwapchain even when vkCreateSwapchainKHR fails (VUID-VkSwapchainCreateInfoKHR-oldSwapchain-01933).
        if (old) {
            for (uint32_t k = 0; k < g_vk.sc_count; k++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[k], NULL);
            g_vk.sc_count = 0;
            hdr_release();
            vkDestroySwapchainKHR(g_vk.dev, old, NULL);
            old = VK_NULL_HANDLE;
            g_vk.swapchain = VK_NULL_HANDLE;
        }
    }
    if (!hdr_found) {
        ci.imageFormat = sdr_sf.format;
        ci.imageColorSpace = sdr_sf.colorSpace;
        ci.oldSwapchain = old;
        VkResult r = vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &new_sc);
        if (r != VK_SUCCESS) { swapchain_failed("vkCreateSwapchainKHR", r); return; }
    }
    hdr_failed = hdr && !hdr_found;
    if (hdr && !hdr_found && !hdr_refused) {
#ifdef __linux__
        if (g_gamescope_session) {
            if (g_gamescope_wsi_status == HDR_GS_WSI_UNSET)
                LOG("[hdr] Gamescope session, HDR wanted, but ENABLE_GAMESCOPE_WSI is not set. Launch with "
                    "ENABLE_GAMESCOPE_WSI=1 so Gamescope's WSI layer (VK_LAYER_FROG_gamescope_wsi) can expose HDR10. SDR\n");
            else if (g_gamescope_wsi_status == HDR_GS_WSI_DISABLED || g_gamescope_wsi_status == HDR_GS_WSI_DISABLED_BY_FLAG)
                LOG("[hdr] Gamescope session, HDR wanted, but Gamescope WSI is disabled (%s). Set ENABLE_GAMESCOPE_WSI=1 "
                    "(and unset DISABLE_GAMESCOPE_WSI) for HDR10. SDR\n",
                    hdr_linux_gamescope_wsi_name(g_gamescope_wsi_status));
            else if (!strcmp(g_video_driver, "wayland"))
                LOG("[hdr] Gamescope (wayland) session, HDR wanted, but no HDR10 ST2084 format was offered. Gamescope's WSI "
                    "layer currently exposes HDR10 over XWayland (SDL_VIDEO_DRIVER=x11 with ENABLE_GAMESCOPE_WSI=1); check "
                    "that HDR is enabled in Gamescope. SDR\n");
            else
                LOG("[hdr] Gamescope session, HDR wanted, but no HDR10 ST2084 format was offered. Check that HDR is enabled "
                    "in Gamescope (--hdr-enabled) and that VK_LAYER_FROG_gamescope_wsi is installed and loaded. SDR\n");
        } else if (!strcmp(g_video_driver, "wayland")) {
            LOG("[hdr] Wayland session, HDR wanted, but %s %s offers no HDR10 ST2084 format. Mesa 25.1+ and NVIDIA "
                "595.58.03+ advertise it; an older NVIDIA driver needs ENABLE_HDR_WSI=1 and the WSI layer. SDR\n",
                g_driver_name[0] ? g_driver_name : "the Vulkan driver", g_driver_info);
        } else
#endif
            LOG("[vk] HDR wanted, but this display offers no HDR10 swapchain format: SDR\n");
    }
    if (hdr_found) draw.format = VK_FORMAT_B8G8R8A8_UNORM;
    for (uint32_t i = 0; i < g_vk.sc_count; i++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    hdr_release();
    if (old) vkDestroySwapchainKHR(g_vk.dev, old, NULL);
    g_vk.swapchain = new_sc;
    swapchain_made = true;
    vk_reflex_swapchain(g_vk.swapchain, latency);
    g_vk.sc_format = draw.format;
    g_vk.sc_extent = ext;
    g_vk.sc_mode = wanted_present_mode();  // (what was asked: a change of Video > VSync makes it again)
    g_vk.sc_count = 8;
    vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, &g_vk.sc_count, g_vk.sc_images);
    g_hdr = hdr_found;
    if (g_hdr) hdr_make_images(g_vk.sc_count, ext), hdr_metadata_send(g_vk.swapchain);
    for (uint32_t i = 0; i < g_vk.sc_count; i++) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_vk.sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = draw.format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &g_vk.sc_views[i]));
        if (!g_hdr) continue;
        VkDescriptorImageInfo ii = {vk_default_sampler(false), g_vk.sc_views[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = hdr_sets[i], .dstBinding = 0,
                                  .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                  .pImageInfo = &ii};
        rec_UpdateDescriptorSets(1, &w);
    }
    sc_hdr_headroom = g_hdr_headroom;
    sc_hdr_display = g_hdr_display ? 1 : 0;
    if (g_hdr) {
        const char *why = "display HDR is on";
        if (g_settings.hdr == HDR_ON) why = "Video > HDR is On";
#ifdef _WIN32
        else why = "Windows HDR is on for this display";
#elif defined(__linux__)
        else if (g_gamescope_session) why = "Gamescope HDR is on for this display";
        else if (!strcmp(g_video_driver, "wayland")) why = "Wayland compositor HDR is on for this display";
#endif
        LOG("[vk] HDR10 output (%s), SDR white at %.0f nits\n", why, g_hdr_white);
    }
}

// While the swapchain is HDR10: the frame drawn into image i (8-bit, sRGB-encoded) written into the swapchain's image
static void hdr_write(VkCommandBuffer cb, uint32_t i);

// ================================================================== present timing
// SAVAGEWIND_LOG_PRESENT=<frames> (tests): every <frames> presents, a "[present]" line with how evenly the frames went
// to the display: when vkQueuePresentKHR was called and, with VK_KHR_present_wait, when each frame was shown (a
// thread of its own waits for each present id). Per series: the mean time between frames, its standard deviation,
// the 99th percentile of how far one is from the median, and the share 2 ms or more off; and present to shown.
// SAVAGEWIND_PRESENT_CSV=<file> also writes every present there (pt_report).
#define PT_RING 2048
static struct { uint64_t call, shown, id, ret; int kind; } pt[PT_RING];  // (by the presents' count; id: the present id it was given)
static pthread_mutex_t pt_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pt_cv = PTHREAD_COND_INITIALIZER;
static uint64_t pt_n;            // the presents timed (1, 2, ...; one count across swapchains)
static uint64_t pt_next;         // the next one the waiter waits for
static uint64_t pt_from;         // the first one of the current report
static VkSwapchainKHR pt_sc;     // the swapchain those presents went to (NULL while it is being made again)
static bool pt_waiting;          // the waiter is inside vkWaitForPresentKHR
static int pt_every = -1;
static int pt_kind;             // (the CSV) frame generation's kind of the present being made: 0 plain, 1 generated, 2 after one

static int pt_cmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

// "every 16.67 ms (sd 0.21, p99 off 0.80, 0.4% >= 2 ms off)" for the timestamps t[0..n) (0: unknown, left out)
static void pt_series(const uint64_t *t, int n, char *out, size_t cap) {
    static double d[PT_RING], dev[PT_RING];
    int k = 0;
    for (int i = 1; i < n; i++)
        if (t[i] && t[i - 1] && t[i] >= t[i - 1]) d[k++] = (t[i] - t[i - 1]) / 1e6;
    if (k < 2) { snprintf(out, cap, "-"); return; }
    double sum = 0, sq = 0;
    for (int i = 0; i < k; i++) sum += d[i], sq += d[i] * d[i];
    double mean = sum / k, sd = sqrt(fmax(0, sq / k - mean * mean));
    memcpy(dev, d, k * sizeof *d);
    qsort(dev, k, sizeof *dev, pt_cmp);
    double med = dev[k / 2];
    int off = 0;
    for (int i = 0; i < k; i++) dev[i] = fabs(d[i] - med), off += dev[i] >= 2.0;
    qsort(dev, k, sizeof *dev, pt_cmp);
    snprintf(out, cap, "every %.2f ms (sd %.2f, p99 off %.2f, %.1f%% >= 2 ms off)", mean, sd, dev[k * 99 / 100],
             100.0 * off / k);
}

// (pt_m held) the report for presents pt_from .. last
static void pt_report(uint64_t last) {
    static uint64_t call[PT_RING], shown[PT_RING];
    int n = 0;
    double lat = 0, lat2 = 0;
    int nl = 0;
    for (uint64_t k = pt_from; k <= last && n < PT_RING; k++, n++) {
        call[n] = pt[k % PT_RING].call, shown[n] = pt[k % PT_RING].shown;
        if (shown[n] && call[n] && shown[n] >= call[n]) {
            double l = (shown[n] - call[n]) / 1e6;
            lat += l, lat2 += l * l, nl++;
        }
    }
    static FILE *csv;  // SAVAGEWIND_PRESENT_CSV=<file>: every present, "id,presented ns,shown ns,target fps"
    static int csv_open;
    if (!csv_open++ && getenv("SAVAGEWIND_PRESENT_CSV")) csv = fopen(getenv("SAVAGEWIND_PRESENT_CSV"), "w");
    for (int i = 0; csv && i < n; i++)
        fprintf(csv, "%llu,%llu,%llu,%d,%llu,%llu,%d\n", (unsigned long long)(pt_from + i), (unsigned long long)call[i],
                (unsigned long long)shown[i], framepace_target(), (unsigned long long)pt[(pt_from + i) % PT_RING].id,
                (unsigned long long)pt[(pt_from + i) % PT_RING].ret, pt[(pt_from + i) % PT_RING].kind);
    if (csv) fflush(csv);
    pt_from = last + 1;
    char a[160], b[160] = "-";
    pt_series(call, n, a, sizeof a);
    if (g_vk.present_wait) pt_series(shown, n, b, sizeof b);
    double lm = nl ? lat / nl : 0, lsd = nl ? sqrt(fmax(0, lat2 / nl - lm * lm)) : 0;
    LOG("[present] %s, target %d fps, %d frames: presented %s; shown %s; present to shown %.2f ms (sd %.2f)\n",
        present_mode_name(g_vk.sc_mode), framepace_target(), n, a, b, lm, lsd);
}

static void *pt_waiter(void *arg) {
    (void)arg;
    PFN_vkWaitForPresentKHR wait = (PFN_vkWaitForPresentKHR)vkGetDeviceProcAddr(g_vk.dev, "vkWaitForPresentKHR");
    int timeouts = 0;
    pthread_mutex_lock(&pt_m);
    for (;;) {
        while (!pt_sc || pt_next > pt_n) pthread_cond_wait(&pt_cv, &pt_m);
        uint64_t k = pt_next, id = pt[k % PT_RING].id;
        VkSwapchainKHR sc = pt_sc;
        pt_waiting = true;
        pthread_mutex_unlock(&pt_m);
        VkResult r = wait(g_vk.dev, sc, id, 200000000ull);
        uint64_t now = SDL_GetTicksNS();
        pthread_mutex_lock(&pt_m);
        pt_waiting = false;
        pthread_cond_broadcast(&pt_cv);
        if (sc != pt_sc || k != pt_next) continue;  // (the swapchain was made again meanwhile)
        if (r == VK_SUCCESS) {
            pt[k % PT_RING].shown = now;
            pt_next++, timeouts = 0;
            if (k - pt_from + 1 >= (uint64_t)pt_every) pt_report(k);
        } else if (r == VK_TIMEOUT && ++timeouts < 3) {
        } else {  // (a hidden window is never shown: from here on, the presents alone)
            LOG("[present] waiting for present %llu: %d; reporting the presents alone\n", (unsigned long long)id, r);
            g_vk.present_wait = false;
            pthread_mutex_unlock(&pt_m);
            return NULL;
        }
    }
}

// (testing) SAVAGEWIND_DEBUG_PRESENT_LIMIT=<fps>: each present held until 1/fps after the last one, inside the present
// call, as an external frame limiter does (RivaTuner hooks vkQueuePresentKHR, Radeon Chill holds it in the driver):
// the thread that presents waits there, not the game
static void external_limiter(void) {
    static double iv = -1;
    static uint64_t next;
    if (iv < 0) {
        const char *e = getenv("SAVAGEWIND_DEBUG_PRESENT_LIMIT");
        iv = e && atof(e) > 0 ? 1e9 / atof(e) : 0;
        if (iv > 0) LOG("[vk] presents held to %.1f fps inside the present (an external limiter, testing)\n", 1e9 / iv);
    }
    if (iv <= 0) return;
    uint64_t now = SDL_GetTicksNS();
    if (next > now) SDL_DelayPrecise(next - now), now = next;
    next = next && now - next < (uint64_t)iv ? next + (uint64_t)iv : now + (uint64_t)iv;
}

// (exit) set before teardown: no present reaches the driver after it (the surface is gone; a present hook would fault)
static _Atomic bool g_closing;

// vkQueuePresentKHR, timed and given a present id for the waiter when SAVAGEWIND_LOG_PRESENT asks. rid: NVIDIA Reflex's
// id of the game's frame presented (reflex.c; 0: none, as frame generation's frames). Present ids: Reflex's, and with
// the present timing one for every present, for the waiter; one increasing sequence (each must be above the last the
// swapchain had). A Reflex id not above the last one given (more presents in between than its gap of 8) goes without.
static uint64_t present_id_last;  // (g_vk_queue_lock: every present is made under it)
static VkResult queue_present(VkQueue q, const VkPresentInfoKHR *info, uint64_t rid) {
    if (atomic_load_explicit(&g_closing, memory_order_acquire))
        return VK_ERROR_OUT_OF_DATE_KHR;  // (exit) stale, as a closed window is
    external_limiter();
    if (info->swapchainCount > 0 && info->pSwapchains) hdr_metadata_tick(info->pSwapchains[0]);
    if (pt_every < 0) {
        const char *e = getenv("SAVAGEWIND_LOG_PRESENT");
        pt_every = e ? atoi(e) : 0;
        if (pt_every > PT_RING) pt_every = PT_RING;
        if (pt_every > 0) {
            LOG("[present] timing every %d presents; shown times %s\n", pt_every,
                g_vk.present_wait ? "from VK_KHR_present_wait" : "not available");
            if (g_vk.present_wait) { pthread_t t; pthread_create(&t, NULL, pt_waiter, NULL); }
        }
    }
    bool timed = pt_every > 0;
    uint64_t id = rid > present_id_last ? rid : timed && g_vk.present_wait ? present_id_last + 1 : 0;
    if (id) present_id_last = id;
    VkPresentIdKHR pid = {.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &id};
    VkPresentInfoKHR pi = *info;
    if (id) pi.pNext = &pid;
    bool mark = id && id == rid;
    if (mark) vk_reflex_present_marker(info->pSwapchains[0], id, false);
    if (!timed) {
        uint64_t t0 = start_watch_on() ? SDL_GetTicksNS() : 0;
        VkResult r = vkQueuePresentKHR(q, &pi);
        if (t0) start_watch_took(START_PRESENT, SDL_GetTicksNS() - t0);
        if (mark) vk_reflex_present_marker(info->pSwapchains[0], id, true);
        return r;
    }
    // The waiter is told of the present before the call: a present the driver holds on to (frame generation's first of
    // a pair, 10-14 ms) was otherwise timed as shown when the call came back.
    uint64_t t = SDL_GetTicksNS();
    pthread_mutex_lock(&pt_m);
    uint64_t k = ++pt_n;
    if (!pt_from) pt_from = k;
    pt[k % PT_RING].call = t, pt[k % PT_RING].shown = 0, pt[k % PT_RING].id = id, pt[k % PT_RING].ret = 0;
    pt[k % PT_RING].kind = pt_kind;
    pt_sc = info->pSwapchains[0];
    if (g_vk.present_wait) pthread_cond_broadcast(&pt_cv);
    pthread_mutex_unlock(&pt_m);
    VkResult r = vkQueuePresentKHR(q, &pi);
    if (mark) vk_reflex_present_marker(info->pSwapchains[0], id, true);
    pthread_mutex_lock(&pt_m);
    pt[k % PT_RING].ret = SDL_GetTicksNS();
    if (g_vk.present_wait) pthread_cond_broadcast(&pt_cv);
    else if (k - pt_from + 1 >= (uint64_t)pt_every) pt_report(k);
    pthread_mutex_unlock(&pt_m);
    return r;
}

// (before the swapchain goes) the waiter lets go of it; what it hadn't seen shown is left out
static void pt_retire(void) {
    if (pt_every <= 0) return;
    pthread_mutex_lock(&pt_m);
    pt_sc = VK_NULL_HANDLE;
    while (pt_waiting) pthread_cond_wait(&pt_cv, &pt_m);
    pt_next = pt_n + 1;
    pthread_mutex_unlock(&pt_m);
}

static void recreate_swapchain(void) {
    if (atomic_load_explicit(&g_closing, memory_order_acquire)) return;  // (exit) no surface left to make again
    vk_present_idle();
    pt_retire();
    rec_drain();
    vkDeviceWaitIdle(g_vk.dev);
#ifdef __linux__
    if (g_gamescope_session) atomic_store_explicit(&g_gamescope_hdr, -1, memory_order_release);
#endif
    create_swapchain();
}

// ================================================================== present thread
// vkQueuePresentKHR waits until the GPU has finished the frame (NVIDIA on Windows, windowed). On the game's GPU thread
// that wait (13-18 ms on a fifth of the open-world frames: the frame's last submission goes to the GPU just before)
// came on top of translating the next frame, and BOTW's frame timer dropped the game to 20 fps (interval 3) whenever
// three frames in a row ran over 31.7 ms. On the console a present only queues the frame. Here a thread of its own
// presents, on a second queue of the same family (queues are externally synchronized: the GPU thread keeps submitting
// on the first one meanwhile). The presents queue up (frame generation's pair: the game's frame waits there while the
// next frame is drawn); vkQueuePresentKHR and vkAcquireNextImageKHR take sc_lock (the swapchain is externally
// synchronized). The next frame begins once only a game frame after a generated one is still waiting (vk_frame_begin:
// one frame at a time otherwise, as before); a swapchain change and teardown wait for them all.
// Only with SAVAGEWIND_VK_PRESENT_THREAD=1 now (create_device: one queue by default, #36, #293); otherwise presents on
// the calling thread.
pthread_mutex_t g_vk_queue_lock = PTHREAD_MUTEX_INITIALIZER;  // (vk.h)
static pthread_mutex_t pres_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pres_cv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t sc_lock = PTHREAD_MUTEX_INITIALIZER;
// (reflex.c) NVIDIA Reflex's calls name the swapchain from the game's threads while acquires and presents have it
void vk_swapchain_lock(void) { pthread_mutex_lock(&sc_lock); }
void vk_swapchain_unlock(void) { pthread_mutex_unlock(&sc_lock); }
enum { PRES_Q = 8 };
static struct { VkSwapchainKHR sc; VkSemaphore sem; uint32_t img; int kind, pos, n; uint64_t seq, rid, at; bool go; } presq[PRES_Q];
static int presq_head, presq_n;  // (pres_m) queued or being presented
static _Atomic int pres_stale;   // that present said the swapchain is out of date or suboptimal
// Frame generation (exec.c vk_fg_generate) presents two frames for each the game draws, the generated one, then the
// game's (PRES_GEN, PRES_AFTER_GEN). The display shows a frame when the GPU has drawn it, not when it is handed over:
// the GPU runs a frame or two behind (present to shown ~33 ms at 50 drawn fps), and both frames of a pair are done
// within a millisecond of each other. Spacing the presents by the CPU's clock left them on screen together and then a
// long gap (with VSync's FIFO and with G-SYNC: ghosting while the camera moved). So each is presented once the GPU has
// drawn it, the generated one at once, the game's half the time between generated frames after it, as AMD's frame
// interpolation swapchain does. DLSS's multi frame generation makes n frames between each two (n = 2, 3): the first
// at once, the others and the game's evenly after it, pos / (n + 1) of the game's frame time (PRES_AFTER_GEN, pos 1..n).
enum { PRES_PLAIN, PRES_GEN, PRES_AFTER_GEN };

static _Atomic int pres_threads;    // present threads running: present_threaded and fg_pacer each make one
static _Atomic bool pres_stopping;  // (exit) present_thread_stop(): leave the loop

// ---- frame generation's presents in their place among the submissions
// The driver makes a present in its turn: vkQueuePresentKHR comes back, and the frame is shown, once the GPU has done
// every submission it was given before the call (NVIDIA, Windows; on a second queue of the device too). The GPU is a
// frame behind the translation when it is the limit, so a game's frame presented half an interval after the generated
// one waited behind the whole next frame and was shown as that one's generated frame came: generated frames were on
// screen 22 ms of every 25 and the game's 3 (RTX 3060, 2560x1440, 40 drawn fps, FSR 3 frame generation; Link's legs and
// the Master Cycle Zero seemed to step back and forth), and nothing an earlier call could change, the next frame's
// submissions being there already.
// So while one of these presents waits its turn the submissions wait for it (vk_present_submit_gate, the recorder
// before each one): none after the generated frame's own until the GPU has drawn it, then one at a time, each once the
// GPU has done the one before. A frame can be shown only between two submissions, and a few of BOTW's take 5-8 ms of
// the GPU, so each present has a time (fg_plan, from when the GPU was given each submission of the frame before and had
// done it, fg_watch): the ends of submissions, or any moment with nothing for the GPU to do, nearest half an interval
// apart, the generated frame held for up to 0.3 of one if that makes the two halves even. When the GPU has done all it
// was given and the recorder has the next, the present is made there if that is nearer its time than the end of that
// submission would be (as long as the one a frame ago that began then); at its time otherwise. The GPU is not left
// without work for longer than a present takes.
// SAVAGEWIND_VK_FG_GATE=0: as before, by the clock alone.
#define FGW_RING 1024
#define FG_PROF 96
static _Atomic uint64_t fgw_seq[FGW_RING], fgw_done[FGW_RING];  // when the GPU had done each submission (fg_watch)
static _Atomic uint64_t fgw_given[FGW_RING];                    // ... and when it was ready for it (vk_present_submit_gate)
static _Atomic uint64_t fg_last_ns;  // the last time one of frame generation's presents was queued
static _Atomic int pres_fg_waiting;  // those queued for the present thread and not made yet
static uint64_t fg_drawn;            // (pres_m) when the GPU had drawn the last generated frame
static double fg_begin[FG_PROF], fg_took[FG_PROF];  // (pres_m) the frame before: each submission's start after its
static int fg_nprof;                                // generated frame was drawn, and how long the GPU took (ns)
static int fg_gate_on = -1;

static bool fg_gate(void) {
    if (fg_gate_on < 0) fg_gate_on = !getenv("SAVAGEWIND_VK_FG_GATE") || atoi(getenv("SAVAGEWIND_VK_FG_GATE"));
    return fg_gate_on;
}

static uint64_t fgw_when(uint64_t seq) {
    return atomic_load_explicit(&fgw_seq[seq % FGW_RING], memory_order_acquire) == seq
               ? atomic_load_explicit(&fgw_done[seq % FGW_RING], memory_order_acquire) : 0;
}

static void *fg_watch(void *arg) {
    (void)arg;
    prof_thread_name("fg watch");
    uint64_t v = 0;
    bool idle = true;
    while (!atomic_load_explicit(&pres_stopping, memory_order_acquire)) {
        if (SDL_GetTicksNS() - atomic_load_explicit(&fg_last_ns, memory_order_acquire) > 1000000000ull) {
            idle = true;  // (no frames generated now: nothing to time)
            SDL_Delay(20);
            continue;
        }
        if (idle) { vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v); idle = false; }
        uint64_t want = v + 1, nv = v;
        VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                                  .pValues = &want};
        if (vkWaitSemaphores(g_vk.dev, &wi, 50000000ull) != VK_SUCCESS) continue;
        uint64_t now = SDL_GetTicksNS();
        vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &nv);
        for (uint64_t q = nv - v > FGW_RING ? nv - FGW_RING + 1 : v + 1; q <= nv; q++) {
            atomic_store_explicit(&fgw_seq[q % FGW_RING], 0, memory_order_release);
            atomic_store_explicit(&fgw_done[q % FGW_RING], now, memory_order_release);
            atomic_store_explicit(&fgw_seq[q % FGW_RING], q, memory_order_release);
        }
        v = nv;
    }
    atomic_fetch_sub_explicit(&pres_threads, 1, memory_order_release);
    return NULL;
}

static void pres_timedwait(uint64_t ns);

// (pres_m held) how long the GPU took over the submission that began nearest `after` (ns after the generated frame was
// drawn) a frame ago; 0: not known
static double fg_guess(double after) {
    double best = 1e18, took = 0;
    for (int i = 0; i < fg_nprof; i++)
        if (fabs(fg_begin[i] - after) < best) best = fabs(fg_begin[i] - after), took = fg_took[i];
    return took;
}

// (the recorder, before each submission; record.c) See above. A quarter of a second at most: never why a frame
// stands still.
#ifdef _WIN32
// (the present thread) until the recorder says h->go, or for ns. A timed wait on a condition goes by the system's timer,
// 15.6 ms when the window is not in view: presents due at 16.7 ms were made at 17 to 29. This timer has its own
static void *_Atomic fg_go;
__declspec(dllimport) void *__stdcall CreateWaitableTimerExW(void *sa, const wchar_t *name, unsigned long flags,
                                                             unsigned long access);
__declspec(dllimport) int __stdcall SetWaitableTimer(void *timer, const int64_t *due, long period, void *done, void *arg,
                                                     int resume);
__declspec(dllimport) void *__stdcall CreateEventW(void *sa, int manual, int set, const wchar_t *name);
__declspec(dllimport) int __stdcall SetEvent(void *event);
__declspec(dllimport) unsigned long __stdcall WaitForMultipleObjects(unsigned long n, void *const *h, int all,
                                                                     unsigned long ms);
static void fg_wait_go(uint64_t ns) {
    static void *timer;
    void *ev = atomic_load_explicit(&fg_go, memory_order_acquire);
    if (!ev) {
        timer = CreateWaitableTimerExW(NULL, NULL, 2, 0x1F0003);  // (high resolution; all access)
        if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, 0x1F0003);  // (Windows 10 before 1803)
        atomic_store_explicit(&fg_go, ev = CreateEventW(NULL, 0, 0, NULL), memory_order_release);
        return;  // (h->go is looked at again: said before there was an event for it)
    }
    int64_t due = -(int64_t)(ns / 100);
    if (!timer || !SetWaitableTimer(timer, &due, 0, NULL, NULL, 0)) { SDL_DelayNS(ns < 500000 ? ns : 500000); return; }
    void *h[2] = {ev, timer};
    WaitForMultipleObjects(2, h, 0, 100);  // (an event left over from another present: looked at again too)
}
#endif
static void submit_gate(uint64_t seq) {
    if (!atomic_load_explicit(&pres_fg_waiting, memory_order_acquire)) return;
    pthread_mutex_lock(&pres_m);
    uint64_t t0 = SDL_GetTicksNS();
    while (presq_n && !atomic_load_explicit(&pres_stopping, memory_order_acquire)) {
        __typeof__(presq[0]) *h = &presq[presq_head];
        if (h->kind == PRES_PLAIN || !h->at || seq <= h->seq) break;  // (at 0: not gated; 1: its time is not known yet)
        uint64_t now = SDL_GetTicksNS();
        if (now - t0 > 250000000ull) break;
        if (h->at > 1 && !h->go) {
            uint64_t given = rec_submitted(), v = 0;
            vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v);
            if (v < given) {  // (one at a time: until the GPU has done what it has, or the present is made)
                pthread_mutex_unlock(&pres_m);
                VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                          .pSemaphores = &g_vk.timeline, .pValues = &given};
                vkWaitSemaphores(g_vk.dev, &wi, 2000000);
                pthread_mutex_lock(&pres_m);
                continue;
            }
            if ((double)now + fg_guess((double)now - (double)fg_drawn) / 2 < (double)h->at) break;  // (this one first)
            h->go = true;  // (the present here: nearer its time than after this submission)
            pthread_cond_broadcast(&pres_cv);
#ifdef _WIN32
            void *ev = atomic_load_explicit(&fg_go, memory_order_acquire);
            if (ev) SetEvent(ev);
#endif
        }
        pres_timedwait(20000000);
    }
    pthread_mutex_unlock(&pres_m);
}
void vk_present_submit_gate(uint64_t seq) {
    // (as it gets here, not as it leaves: the wait in the gate is not time without work for the GPU. Counted as such,
    // each present was put in the wait the one before had made, and a scene drawn at 66 fps went down to 25)
    atomic_store_explicit(&fgw_given[seq % FGW_RING], SDL_GetTicksNS(), memory_order_release);
    submit_gate(seq);
}

// (present thread; the generated frame of a group of n + 1 presents, submission gen, is drawn, at `done`) The frame
// that ends with it, as the GPU did it (fg_begin, fg_took), and from it when each present of the group is due, ns
// after `done` (due[0] the generated frame's, due[pos] the others'; see above).
static void fg_plan(uint64_t gen, uint64_t done, int n, double gen_iv, double *due) {
    static uint64_t prev_done, prev_real;  // (the group before: its generated frame drawn, its game's frame's submission)
    static double kept[4];
    static int logs = -1;
    if (logs < 0) logs = getenv("SAVAGEWIND_FG_LOG") != NULL;
    double iv = (double)(done - prev_done), end[FG_PROF], idle[FG_PROF];  // (idle: until the next one was ready)
    int m = 0;
    uint64_t real = 0;
    pthread_mutex_lock(&pres_m);
    for (int i = 1; i < presq_n && !real; i++) {
        const __typeof__(presq[0]) *e = &presq[(presq_head + i) % PRES_Q];
        if (e->kind != PRES_AFTER_GEN) break;
        if (e->pos == e->n) real = e->seq;
    }
    bool known = prev_done && prev_real && gen > prev_real && gen - prev_real < FG_PROF && done > prev_done && iv < 2e8;
    if (known) {
        double last = 0;
        for (uint64_t q = prev_real; q < gen; q++) {
            uint64_t t = fgw_when(q);
            if (!t || t < prev_done || (double)(t - prev_done) < last) continue;  // (not timed: joined to the next)
            uint64_t given = atomic_load_explicit(&fgw_given[q % FGW_RING], memory_order_acquire);
            double begin = given > prev_done && given < t ? fmax(last, (double)(given - prev_done)) : last;
            if (m) idle[m - 1] = begin;
            fg_begin[m] = begin, fg_took[m] = (double)(t - prev_done) - begin;
            idle[m] = end[m] = last = (double)(t - prev_done);
            m++;
        }
        uint64_t given = atomic_load_explicit(&fgw_given[gen % FGW_RING], memory_order_acquire);
        if (m && given > prev_done && given < done) idle[m - 1] = fmax(end[m - 1], (double)(given - prev_done));
        fg_nprof = m;
    }
    fg_drawn = done;
    pthread_mutex_unlock(&pres_m);
    for (int p = 0; p <= n && p < 4; p++) due[p] = (known ? iv : gen_iv) * p / (n + 1);  // (not known: by the clock)
    if (known && m) {
        // the generated frame at once or at the end of a submission within 0.3 of the interval, the others at the
        // ends nearest their share after it: the choice with the least unevenness, 0.3 ms of it for each ms held.
        // While the GPU has nothing to do a present can be made at any time, and that is where most of a frame goes
        // when the frame rate is limited: its share, exactly. Taking the ends alone, the game's frame at 30 drawn a
        // second was due 29 ms after the generated one in place of 17, and the choice changed nearly every frame
        double best = 1e18, pick[4] = {0};
        for (int i = -1; i < m; i++) {
            double first = i < 0 ? 0 : end[i], cost = first * 0.3, c[4] = {first};
            if (first > iv * 0.3) break;
            for (int p = 1; p <= n && p < 4; p++) {
                double want = first + iv * p / (n + 1), off = 1e18;
                for (int k = i; k < m; k++) {
                    double at = k < 0 ? fmin(want, fg_begin[0]) : fmin(fmax(want, end[k]), idle[k]);
                    if (at > first && fabs(at - want) < off) off = fabs(at - want), c[p] = at;
                }
                cost += off;
            }
            // (what the frame before had stays unless another choice is clearly better: 0.06 of the interval)
            bool same = true;
            for (int p = 0; p <= n && p < 4; p++) same = same && fabs(c[p] - kept[p]) < 2e6;
            if (same) cost -= fmax(0.5e6, iv * 0.06);
            if (cost < best) { best = cost; memcpy(pick, c, sizeof pick); }
        }
        if (best < 1e17) {
            static uint64_t told;
            bool moved = false;
            for (int p = 0; p <= n && p < 4; p++) moved = moved || fabs(pick[p] - kept[p]) >= 1.5e6;
            if (logs && (moved || told % 240 == 0) && told++ < 100000)
                LOG("[fg] presents due %.1f %.1f %.1f %.1f ms after the generated frame is drawn (frame %.1f ms, %d submissions%s)\n",
                    pick[0] / 1e6, pick[1] / 1e6, pick[2] / 1e6, pick[3] / 1e6, iv / 1e6, m, moved ? ", moved" : "");
            memcpy(due, pick, sizeof pick);
            memcpy(kept, pick, sizeof pick);
        }
    }
    prev_done = done;
    if (real) prev_real = real;
}

// (pres_m not held) the time of the present at the head of the queue, for the gate
static void fg_set_at(uint64_t at) {
    pthread_mutex_lock(&pres_m);
    if (presq_n) presq[presq_head].at = at > 1 ? at : 2;
    pthread_cond_broadcast(&pres_cv);
    pthread_mutex_unlock(&pres_m);
}

// Before a present of frame generation's group is made: the generated frame once the GPU has drawn it, the others at
// their time after it. gated (the present thread): each at its time among the submissions, see above.
static void present_wait_turn(int kind, uint64_t seq, int pos, int n, bool gated) {
    static uint64_t last_gen;
    static double gen_iv;  // (between generated frames, averaged: the game's frame time)
    static double due[4];  // (gated) ns after last_gen, by pos
    if (kind == PRES_PLAIN) return;
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    vkWaitSemaphores(g_vk.dev, &wi, 1000000000ull);  // (drawn; a second at most)
    uint64_t now = SDL_GetTicksNS(), at;
    if (kind == PRES_GEN) {
        double dt = last_gen ? (double)(now - last_gen) : 0;
        if (dt > 0 && dt < 1e8) gen_iv = gen_iv > 0 ? gen_iv + (dt - gen_iv) * 0.1 : dt;
        last_gen = now;
        if (!gated) return;
        fg_plan(seq, now, n, gen_iv, due);
        at = now + (uint64_t)due[0];
    } else {
        if (gen_iv <= 0) { if (gated) fg_set_at(2); return; }
        at = last_gen + (uint64_t)(gated ? due[pos < 4 ? pos : 3] : gen_iv * pos / (n + 1));
    }
    if (gated) {  // (until its time, or the recorder says here: vk_present_submit_gate)
        pthread_mutex_lock(&pres_m);
        __typeof__(presq[0]) *h = &presq[presq_head];
        h->at = at > 1 ? at : 2;
        pthread_cond_broadcast(&pres_cv);
        while (!h->go && (now = SDL_GetTicksNS()) + 1500000 < at) {
#ifdef _WIN32
            pthread_mutex_unlock(&pres_m);
            fg_wait_go(at - now - 1500000);
            pthread_mutex_lock(&pres_m);
            if (atomic_load_explicit(&pres_stopping, memory_order_acquire)) break;
#else
            pres_timedwait(at - now - 1500000);
#endif
        }
        bool go = h->go;
        pthread_mutex_unlock(&pres_m);
        if (go) return;
        now = SDL_GetTicksNS();
    }
    if (now < at) SDL_DelayPrecise(at - now);
}

static void *present_thread(void *arg) {
    (void)arg;
    prof_thread_name("present");
    pthread_mutex_lock(&pres_m);
    for (;;) {
        while (!presq_n && !atomic_load_explicit(&pres_stopping, memory_order_acquire)) pthread_cond_wait(&pres_cv, &pres_m);
        if (atomic_load_explicit(&pres_stopping, memory_order_acquire)) {  // (exit) window gone; nothing to present
            presq_head = 0, presq_n = 0;  // (vk_present_idle and present_wait_room wait on these)
            atomic_store_explicit(&pres_fg_waiting, 0, memory_order_release);
            pthread_cond_broadcast(&pres_cv);
            break;
        }
        __typeof__(presq[0]) q = presq[presq_head];
        pthread_mutex_unlock(&pres_m);
        rec_wait_submitted(q.seq);  // (its semaphore's signal must be submitted first: record.c may not have yet)
        present_wait_turn(q.kind, q.seq, q.pos, q.n, fg_gate());
        // Handed over once drawn: capture and overlay layers copy the image inside their vkQueuePresentKHR, on this
        // second queue, without waiting for the first one (#293: OBS's Game Capture showed black or broken frames).
        // NVIDIA's windowed present waited for the GPU anyway. SAVAGEWIND_VK_PRESENT_DRAWN=0: not waited for here.
        static int drawn = -1;
        if (drawn < 0) drawn = !getenv("SAVAGEWIND_VK_PRESENT_DRAWN") || atoi(getenv("SAVAGEWIND_VK_PRESENT_DRAWN"));
        if (drawn && q.kind == PRES_PLAIN) {  // (the frame generation pair: present_wait_turn waited)
            VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                      .pSemaphores = &g_vk.timeline, .pValues = &q.seq};
            vkWaitSemaphores(g_vk.dev, &wi, 1000000000ull);  // (a second at most)
        }
        VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &q.sem,
                               .swapchainCount = 1, .pSwapchains = &q.sc, .pImageIndices = &q.img};
        pthread_mutex_lock(&sc_lock);
        uint64_t tq = SDL_GetTicksNS();
        pthread_mutex_lock(&g_vk_queue_lock);  // (one queue: the recorder submits on it meanwhile)
        pt_kind = q.kind;
        VkResult r = queue_present(g_vk.present_queue, &pi, q.rid);
        pt_kind = 0;
        pthread_mutex_unlock(&g_vk_queue_lock);
        tq = SDL_GetTicksNS() - tq;
        pthread_mutex_unlock(&sc_lock);
        if (q.kind != PRES_PLAIN) atomic_fetch_sub_explicit(&pres_fg_waiting, 1, memory_order_release);
        if (tq > 200000000ull) {  // (#224: a present the driver held on to)
            static int slow;
            if (slow++ < 20) LOG("[vk] present took %llu ms (result %d)\n", (unsigned long long)(tq / 1000000), r);
        }
        bool stale = r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR;
        // (exit) the gate's OUT_OF_DATE is not a stale swapchain: frame_begin would make one on a dead surface
        if (stale && !atomic_load_explicit(&g_closing, memory_order_acquire)) atomic_store(&pres_stale, 1);
        else if (!stale && r != VK_SUCCESS) { static int n; if (n++ < 5) LOG("[vk] present failed: %d\n", r); }
        pthread_mutex_lock(&pres_m);
        presq_head = (presq_head + 1) % PRES_Q;
        presq_n--;
        pthread_cond_broadcast(&pres_cv);
    }
    pthread_mutex_unlock(&pres_m);
    atomic_fetch_sub_explicit(&pres_threads, 1, memory_order_release);  // (exit) present_thread_stop waits on this count
    return NULL;
}

// The present thread, made by whichever of present_threaded and fg_pacer wants one (each its own).
static bool present_thread_start(void) {
    atomic_fetch_add_explicit(&pres_threads, 1, memory_order_relaxed);  // before the create: the stopper must not miss it
    pthread_t t;
    int rc = pthread_create(&t, NULL, present_thread, NULL);
    if (!rc) return true;
    // With nobody draining presq, present_wait_room would wait forever on the next plain frame or group.
    atomic_fetch_sub_explicit(&pres_threads, 1, memory_order_relaxed);
    LOG("[vk] could not start the present thread (pthread_create: %d)\n", rc);
    return false;
}

static bool present_threaded(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SAVAGEWIND_VK_PRESENT_THREAD");
        on = g_vk.present_queue != g_vk.queue && !(e && !strcmp(e, "0")) && present_thread_start();
        LOG("[vk] presents on %s\n", on ? "a thread of their own (second queue)" : "the calling thread");
    }
    return on;
}

// Frame generation's pair with one queue (the default): each of the two is presented once the GPU has drawn it, the
// game's frame half an interval after the generated one (present_wait_turn). The translating thread did those waits
// itself: it stood still for the GPU's whole frame and then for half the interval it had just made longer, so the game
// drew at a quarter of its rate with the GPU half idle (RTX 3060, 1440p, no frame limit, Great Plateau: 101 fps
// without frame generation, 47 presented with it). The present thread makes them instead, on the same queue
// (g_vk_queue_lock), and the translating thread goes on to the next frame; present_wait_room still holds it at two
// pairs ahead. Plain presents stay with the recorder, except while the thread still has some to make (their order).
// SAVAGEWIND_VK_FG_PACER=0: on the calling thread, as before.
static bool fg_pacer(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SAVAGEWIND_VK_FG_PACER");
        on = !(e && !strcmp(e, "0")) && present_thread_start();
        LOG("[vk] frame generation's presents made by %s\n", on ? "the present thread, on the game's queue" : "the calling thread");
    }
    return on;
}

// (exit) stop the present thread (both present_threaded and fg_pacer make it). Takes no GPU lock, so the exit handler can wait under one; bounded (detached).
static void present_thread_stop(void) {
    if (!atomic_load_explicit(&pres_threads, memory_order_acquire)) return;
    atomic_store_explicit(&pres_stopping, true, memory_order_release);
    pthread_mutex_lock(&pres_m);
    pthread_cond_broadcast(&pres_cv);  // (it may be asleep with an empty queue)
    pthread_mutex_unlock(&pres_m);
    uint64_t t0 = SDL_GetTicksNS();
    while (atomic_load_explicit(&pres_threads, memory_order_acquire) > 0) {
        if (SDL_GetTicksNS() - t0 > 2000000000ull) { LOG("[vk] present thread stop timed out\n"); break; }
        SDL_Delay(1);
    }
}

static void pres_timedwait(uint64_t ns) {  // (pres_m held)
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)(ns % 1000000000ull);
    ts.tv_sec += (time_t)(ns / 1000000000ull);
    if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    pthread_cond_timedwait(&pres_cv, &pres_m, &ts);
}

void vk_present_idle(void) {
    pthread_mutex_lock(&pres_m);
    // (exit) bounded only while stopping: after a timed-out present_thread_stop nothing drains the queue, so
    // don't hang; non-exit callers (recreate, backend_reset) still wait for the queue to empty as before.
    uint64_t t0 = SDL_GetTicksNS();
    while (presq_n) {
        if (atomic_load_explicit(&pres_stopping, memory_order_acquire)) {
            if (SDL_GetTicksNS() - t0 > 2000000000ull) { LOG("[vk] present idle timed out\n"); break; }
        }
        pres_timedwait(2000000);
    }
    pthread_mutex_unlock(&pres_m);
}

// Before the next window image is drawn: no plain present waiting (one frame at a time, as before), at most n + 1 of
// frame generation's (the previous group's frames still waiting their turn, this group's first generated one)
static void present_wait_room(void) {
    pthread_mutex_lock(&pres_m);
    for (;;) {
        bool plain = false;
        int n = 1;
        for (int i = 0; i < presq_n; i++) {
            plain |= presq[(presq_head + i) % PRES_Q].kind == PRES_PLAIN;
            if (presq[(presq_head + i) % PRES_Q].n > n) n = presq[(presq_head + i) % PRES_Q].n;
        }
        if (!plain && presq_n <= n + 1) break;
        if (atomic_load_explicit(&pres_stopping, memory_order_acquire)) break;  // (exit) no thread left to drain the queue
        pthread_cond_wait(&pres_cv, &pres_m);
    }
    pthread_mutex_unlock(&pres_m);
}

// The next window image, or VK_TIMEOUT when none came within ACQUIRE_GIVE_UP_NS (#224). This used to wait without an
// end: with the present thread it asked again every 2 ms for as long as the driver said VK_TIMEOUT / VK_NOT_READY,
// holding the GPU lock (backend_present), so the game, the movie and the "[vk]" lines stood still for good with one
// core busy. An exclusive fullscreen window that loses the focus is minimised by SDL and gives its display mode back;
// a swapchain that no longer gets an image back then (and never says out of date) kept it there. Now the frame is left
// out (vk_frame_begin), the swapchain is made again, and the next frame tries anew.
// SAVAGEWIND_TEST_ACQUIRE_TIMEOUT=<frame>,<frames> (tests): from that presented frame on, for that many, every acquire
// answers VK_TIMEOUT at once, as that driver did.
#define ACQUIRE_GIVE_UP_NS 250000000ull
static uint64_t presented_frames(void);
static bool acquire_test_timeout(void) {
    static long from = -1, n;
    if (from < 0) {
        const char *e = getenv("SAVAGEWIND_TEST_ACQUIRE_TIMEOUT");
        from = 0;
        if (e && sscanf(e, "%ld,%ld", &from, &n) != 2) from = 0;
    }
    uint64_t f = presented_frames();
    return from > 0 && f >= (uint64_t)from && f < (uint64_t)(from + n);
}

static bool present_on_recorder(void);
static VkResult acquire_image(VkSemaphore sem, uint32_t *img) {
    bool threaded = present_threaded() || present_on_recorder();  // (another thread presents: sc_lock, short waits)
    uint64_t t0 = SDL_GetTicksNS();
    for (;;) {  // (threaded: a short timeout at a time, not holding the swapchain while the present thread needs it)
        uint64_t tc = SDL_GetTicksNS();
        VkResult r;
        if (acquire_test_timeout()) r = VK_TIMEOUT;
        else if (!threaded) {  // (sc_lock: Reflex's calls, reflex.c; nobody else presents meanwhile)
            pthread_mutex_lock(&sc_lock);
            r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, ACQUIRE_GIVE_UP_NS, sem, VK_NULL_HANDLE, img);
            pthread_mutex_unlock(&sc_lock);
        } else {
            pthread_mutex_lock(&sc_lock);
            r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, 2000000, sem, VK_NULL_HANDLE, img);
            pthread_mutex_unlock(&sc_lock);
        }
        if (r != VK_TIMEOUT && r != VK_NOT_READY) return r;
        uint64_t now = SDL_GetTicksNS();
        if (now - t0 >= ACQUIRE_GIVE_UP_NS) return VK_TIMEOUT;
        if (now - tc < 1000000) SDL_Delay(1);  // (answered without waiting: not a busy loop)
    }
}

// A plain present made by the recorder thread (record.c), in its turn right after the frame's submission: the
// translating thread queues it and goes on to the next frame instead of waiting for the recorder to have submitted
// (rec_wait_submitted, ~9 % of that thread at Rito on 4 cores) and for the present itself. The recorder owns the queue;
// sc_lock keeps it off the swapchain while the translating thread acquires. A present that says the swapchain is out
// of date or suboptimal is seen at the next one (rec_present_stale), which makes the swapchain again.
// SAVAGEWIND_VK_PRESENT_RECORDER=0: presents on the calling thread after its submission, as before.
#define RECP_N 64
static struct { VkSwapchainKHR sc; VkSemaphore sem; uint32_t img; uint64_t rid; } recp[RECP_N];
static unsigned recp_n;
static _Atomic int rec_present_stale;
static void rec_present_run(void *arg) {
    if (atomic_load_explicit(&g_closing, memory_order_acquire)) return;  // (exit) queued before the close, dropped
    const __typeof__(recp[0]) *q = arg;
    // The presenting thread only queued this work. Its present_ms does not time the recorder's call.
    bool trace = atomic_load_explicit(&g_frametrace_on, memory_order_relaxed);
    uint64_t start = trace ? SDL_GetTicksNS() : 0;
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &q->sem,
                           .swapchainCount = 1, .pSwapchains = &q->sc, .pImageIndices = &q->img};
    pthread_mutex_lock(&sc_lock);
    pthread_mutex_lock(&g_vk_queue_lock);
    VkResult r = queue_present(g_vk.queue, &pi, q->rid);
    pthread_mutex_unlock(&g_vk_queue_lock);
    pthread_mutex_unlock(&sc_lock);
    if (trace) perfcount_add(PC_REC_PRESENT_NS, SDL_GetTicksNS() - start);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) atomic_store(&rec_present_stale, 1);
}
static bool present_on_recorder(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SAVAGEWIND_VK_PRESENT_RECORDER");
        on = rec_on() && !(e && !strcmp(e, "0"));
        LOG("[vk] plain presents made by %s\n", on ? "the recorder thread, after the frame's submission" : "the calling thread");
    }
    return on;
}

// Present window image img once sem is signalled (kind, seq, pos, n: frame generation's group and the frame's
// submission, see present_wait_turn; rid: NVIDIA Reflex's id of the game's frame, queue_present). Returns false when
// the swapchain must be made again.
static bool present_image(uint32_t img, VkSemaphore sem, int kind, uint64_t seq, int pos, int n, uint64_t rid) {
    if (atomic_load_explicit(&g_closing, memory_order_acquire)) return true;  // (exit) no present after the close
    bool threaded = present_threaded();
    if (!threaded) {
        pthread_mutex_lock(&pres_m);
        bool queued = presq_n != 0;
        pthread_mutex_unlock(&pres_m);
        threaded = (kind != PRES_PLAIN || queued) && fg_pacer();
    }
    if (!threaded && kind == PRES_PLAIN && present_on_recorder()) {
        __typeof__(recp[0]) *q = &recp[recp_n++ % RECP_N];
        *q = (__typeof__(recp[0])){g_vk.swapchain, sem, img, rid};
        rec_custom(rec_present_run, q);
        return !atomic_exchange(&rec_present_stale, 0);
    }
    if (!threaded) {
        VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &sem,
                               .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &img};
        rec_wait_submitted(seq);  // (as present_thread)
        present_wait_turn(kind, seq, pos, n, false);
        pthread_mutex_lock(&sc_lock);  // (Reflex's calls, reflex.c)
        pthread_mutex_lock(&g_vk_queue_lock);
        VkResult r = queue_present(g_vk.queue, &pi, rid);
        pthread_mutex_unlock(&g_vk_queue_lock);
        pthread_mutex_unlock(&sc_lock);
        if (atomic_load_explicit(&g_closing, memory_order_acquire)) return true;  // (exit) the gate's OUT_OF_DATE is not a stale swapchain
        return !(r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR);
    }
    pthread_mutex_lock(&pres_m);
    while (presq_n == PRES_Q && !atomic_load_explicit(&pres_stopping, memory_order_acquire)) pthread_cond_wait(&pres_cv, &pres_m);
    // (exit) the thread has left, or the gate landed since the check above: nothing would consume it
    if (presq_n == PRES_Q || atomic_load_explicit(&pres_stopping, memory_order_acquire) ||
        atomic_load_explicit(&g_closing, memory_order_acquire)) { pthread_mutex_unlock(&pres_m); return true; }
    presq[(presq_head + presq_n) % PRES_Q] = (__typeof__(presq[0])){g_vk.swapchain, sem, img, kind, pos, n, seq, rid, 0, false};
    if (kind != PRES_PLAIN && fg_gate()) {  // (gated: its time comes from the present thread, present_wait_turn)
        static int watch;
        presq[(presq_head + presq_n) % PRES_Q].at = 1;
        atomic_store_explicit(&fg_last_ns, SDL_GetTicksNS(), memory_order_release);
        if (!watch++) {
            atomic_fetch_add_explicit(&pres_threads, 1, memory_order_relaxed);
            pthread_t t;
            if (pthread_create(&t, NULL, fg_watch, NULL)) atomic_fetch_sub_explicit(&pres_threads, 1, memory_order_relaxed);
        }
    }
    if (kind != PRES_PLAIN) atomic_fetch_add_explicit(&pres_fg_waiting, 1, memory_order_release);
    presq_n++;
    pthread_cond_broadcast(&pres_cv);
    pthread_mutex_unlock(&pres_m);
    return true;
}

// ================================================================== frames (start screen and game)
// Acquire semaphores rotate per frame in flight; a slot is reused once the submission that waited on it is done.
#define FRAMES 3
static VkSemaphore acquire_sem[FRAMES], done_sem[8];
static uint64_t slot_seq[FRAMES];
static int slot;

static VkSemaphore binary_semaphore(void) {
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore s;
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &s));
    return s;
}

static void image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    rec_CmdPipelineBarrier2(cb, &di);
}

static void hdr_write(VkCommandBuffer cb, uint32_t i) {
    image_barrier(cb, g_vk.sc_images[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    image_barrier(cb, hdr_sc_images[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = hdr_sc_views[i],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, hdr_pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, hdr_layout, 0, 1, &hdr_sets[i], 0, NULL);
    static int srgb = -1;
    if (srgb < 0) srgb = getenv("SAVAGEWIND_HDR_SRGB") != NULL;
    float peak;
    { float g, u; vk_hdr_nits(&peak, &g, &u); }
    float white = g_hdr_white < peak ? g_hdr_white : peak;  // (the peak caps this fallback path too)
    float pc[2] = {white, (float)srgb};
    rec_CmdPushConstants(cb, hdr_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_dyn_forget();
    image_barrier(cb, hdr_sc_images[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
}

// ---- HDR present: the game's float picture (linear, HUD included) and the overlay menu onto the HDR10 swapchain.
// The picture goes to PQ code values in Rec. 2020 at the HUD/menu white (pc.p.z; the tonemap's output is already scaled
// so 1.0 is the HUD's white); the menu, drawn sRGB-encoded into g_vk.sc_images, is decoded and put at that white,
// then blended over it with its coverage. pc.p.w is the peak: the final signal (scene, flashes, particles and menu) is
// clamped to it, so no element can exceed the display's peak. The menu is drawn into an 8-bit image of its own, so
// ImGui keeps its normal sRGB pipelines.
static const char k_hdr_present_vs[] =
    "#version 450\n"
    "void main() {\n"
    "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char k_hdr_pq_fs[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(push_constant) uniform P { vec4 p; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "vec3 pq(vec3 nits) {\n"
    "  const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;\n"
    "  vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(m1));\n"
    "  return pow((c1 + c2 * y) / (1.0 + c3 * y), vec3(m2));\n"
    "}\n"
    "void main() {\n"
    "  vec3 c = max(texelFetch(src, ivec2(gl_FragCoord.xy), 0).rgb, vec3(0.0));\n"
    "  const mat3 to2020 = mat3(0.6274, 0.0691, 0.0164, 0.3293, 0.9195, 0.0880, 0.0433, 0.0114, 0.8956);\n"
    "  vec3 nits = to2020 * c * pc.p.z;\n"
    "  if (pc.p.w > 0.0) nits = min(nits, vec3(pc.p.w));\n"
    "  o = vec4(pq(nits), 1.0);\n"
    "}\n";
static const char k_hdr_ui_fs[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(set = 0, binding = 1) uniform sampler2D ui;\n"
    "layout(push_constant) uniform P { vec4 p; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "vec3 srgb_encode(vec3 c) {\n"
    "  return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, greaterThan(c, vec3(0.0031308)));\n"
    "}\n"
    "vec3 srgb_decode(vec3 c) {\n"
    "  return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), greaterThan(c, vec3(0.04045)));\n"
    "}\n"
    "vec3 pq(vec3 nits) {\n"
    "  const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;\n"
    "  vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(m1));\n"
    "  return pow((c1 + c2 * y) / (1.0 + c3 * y), vec3(m2));\n"
    "}\n"
    "void main() {\n"
    "  const mat3 to2020 = mat3(0.6274, 0.0691, 0.0164, 0.3293, 0.9195, 0.0880, 0.0433, 0.0114, 0.8956);\n"
    "  ivec2 px = ivec2(gl_FragCoord.xy);\n"
    "  vec3 c = max(texelFetch(src, px, 0).rgb, vec3(0.0));\n"
    "  vec3 nits = to2020 * c * pc.p.z;\n"
    "  if (pc.p.w > 0.0) nits = min(nits, vec3(pc.p.w));\n"
    "  vec4 u = texelFetch(ui, px, 0);\n"
    "  if (u.a > 0.0) {\n"
    "    vec3 ui_lin = srgb_decode(clamp(u.rgb / u.a, 0.0, 1.0));\n"
    "    vec3 ui_nits = max(to2020 * ui_lin, vec3(0.0)) * pc.p.z;\n"
    "    if (pc.p.w > 0.0) ui_nits = min(ui_nits, vec3(pc.p.w));\n"
    "    nits = srgb_decode(mix(srgb_encode(nits / pc.p.z), srgb_encode(ui_nits / pc.p.z), clamp(u.a, 0.0, 1.0))) * pc.p.z;\n"
    "  }\n"
    "  o = vec4(pq(nits), 1.0);\n"
    "}\n";
static const char k_hdr_fg_enc_fs[] =  // (float picture -> PQ: .z the UI white in nits; no cap, the present caps)
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(push_constant) uniform P { vec4 p; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "const mat3 to2020 = mat3(0.6274, 0.0691, 0.0164, 0.3293, 0.9195, 0.0880, 0.0433, 0.0114, 0.8956);\n"
    "void main() {\n"
    "  vec3 c = max(texelFetch(src, ivec2(gl_FragCoord.xy), 0).rgb, vec3(0.0));\n"
    "  vec3 y = pow(clamp(to2020 * c * pc.p.z / 10000.0, 0.0, 1.0), vec3(0.1593017578125));\n"
    "  o = vec4(pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375)), 1.0);\n"
    "}\n";
static const char k_hdr_fg_dec_fs[] =  // (PQ -> float picture: the exact inverse of k_hdr_fg_enc_fs)
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(push_constant) uniform P { vec4 p; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "const mat3 to2020 = mat3(0.6274, 0.0691, 0.0164, 0.3293, 0.9195, 0.0880, 0.0433, 0.0114, 0.8956);\n"
    "void main() {\n"
    "  vec3 e = pow(texelFetch(src, ivec2(gl_FragCoord.xy), 0).rgb, vec3(1.0 / 78.84375));\n"
    "  vec3 n = 10000.0 * pow(max(e - 0.8359375, 0.0) / (18.8515625 - 18.6875 * e), vec3(1.0 / 0.1593017578125));\n"
    "  o = vec4(inverse(to2020) * n / pc.p.z, 1.0);\n"
    "}\n";

static VkPipeline hdr_fullscreen_pipe(const char *fs, bool blend, VkFormat fmt) {
    VkShaderModule vs = vk_compile_glsl(k_hdr_present_vs, STAGE_VERTEX, "hdr_present.vert");
    VkShaderModule fm = vk_compile_glsl(fs, STAGE_FRAGMENT, "hdr_present.frag");
    if (!vs || !fm) {
        if (vs) vkDestroyShaderModule(g_vk.dev, vs, NULL);
        if (fm) vkDestroyShaderModule(g_vk.dev, fm, NULL);
        return VK_NULL_HANDLE;
    }
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fm, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                            .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xF};
    if (blend) {
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.colorBlendOp = VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                        .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo dss = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineLayout layout = hdr_pq_layout;  // (blend unused for single-pass HDR composite)
    if (fs == k_hdr_ui_fs) layout = hdr_ui_layout;
    VkGraphicsPipelineCreateInfo gi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &dss,
                                       .pColorBlendState = &cb, .pDynamicState = &ds, .layout = layout};
    VkPipeline p = VK_NULL_HANDLE;
    if (vk_create_graphics_pipelines(VK_NULL_HANDLE, 1, &gi, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    vkDestroyShaderModule(g_vk.dev, vs, NULL);
    vkDestroyShaderModule(g_vk.dev, fm, NULL);
    return p;
}

static void hdr_present_release(void) {
    if (hdr_pq_pipe) vkDestroyPipeline(g_vk.dev, hdr_pq_pipe, NULL), hdr_pq_pipe = VK_NULL_HANDLE;
    if (hdr_ui_pipe) vkDestroyPipeline(g_vk.dev, hdr_ui_pipe, NULL), hdr_ui_pipe = VK_NULL_HANDLE;
    if (hdr_fg_enc_pipe) vkDestroyPipeline(g_vk.dev, hdr_fg_enc_pipe, NULL), hdr_fg_enc_pipe = VK_NULL_HANDLE;
    if (hdr_fg_dec_pipe) vkDestroyPipeline(g_vk.dev, hdr_fg_dec_pipe, NULL), hdr_fg_dec_pipe = VK_NULL_HANDLE;
    if (hdr_pq_layout) vkDestroyPipelineLayout(g_vk.dev, hdr_pq_layout, NULL), hdr_pq_layout = VK_NULL_HANDLE;
    if (hdr_ui_layout) vkDestroyPipelineLayout(g_vk.dev, hdr_ui_layout, NULL), hdr_ui_layout = VK_NULL_HANDLE;
    if (hdr_pres_dsl) vkDestroyDescriptorSetLayout(g_vk.dev, hdr_pres_dsl, NULL), hdr_pres_dsl = VK_NULL_HANDLE;
    if (hdr_ui_dsl) vkDestroyDescriptorSetLayout(g_vk.dev, hdr_ui_dsl, NULL), hdr_ui_dsl = VK_NULL_HANDLE;
    if (hdr_pres_sampler) vkDestroySampler(g_vk.dev, hdr_pres_sampler, NULL), hdr_pres_sampler = VK_NULL_HANDLE;
    hdr_pres_fmt = VK_FORMAT_UNDEFINED;
}

static bool hdr_present_init(void) {
    if (hdr_pq_pipe && hdr_pres_fmt == hdr_format) return true;
    hdr_present_release();
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                              .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0};
    VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1,
                                          .pBindings = &b};
    VkDescriptorSetLayoutBinding ub[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo uli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2,
                                           .pBindings = ub};
    VkPushConstantRange pr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &hdr_pres_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreateSampler(g_vk.dev, &si, NULL, &hdr_pres_sampler) != VK_SUCCESS ||
        vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &hdr_pres_dsl) != VK_SUCCESS ||
        vkCreateDescriptorSetLayout(g_vk.dev, &uli, NULL, &hdr_ui_dsl) != VK_SUCCESS) {
        LOG("[vk] HDR present resources unavailable; the picture goes out unconverted\n");
        hdr_present_release();
        return false;
    }
    VkPipelineLayoutCreateInfo plq = pl, plu = pl;
    if (vkCreatePipelineLayout(g_vk.dev, &plq, NULL, &hdr_pq_layout) != VK_SUCCESS) hdr_pq_layout = VK_NULL_HANDLE;
    plu.pSetLayouts = &hdr_ui_dsl;
    if (vkCreatePipelineLayout(g_vk.dev, &plu, NULL, &hdr_ui_layout) != VK_SUCCESS) hdr_ui_layout = VK_NULL_HANDLE;
    if (hdr_pq_layout) hdr_pq_pipe = hdr_fullscreen_pipe(k_hdr_pq_fs, false, hdr_format);
    if (hdr_ui_layout) hdr_ui_pipe = hdr_fullscreen_pipe(k_hdr_ui_fs, false, hdr_format);
    if (!hdr_pq_pipe || !hdr_ui_pipe) {
        LOG("[vk] HDR present passes unavailable; the picture goes out unconverted\n");
        hdr_present_release();
        return false;
    }
    hdr_pres_fmt = hdr_format;
    return true;
}

// One full-screen draw of the HDR passes: view (in the layout given) through the sampler, nits as the push constants
static void hdr_pass_draw(VkCommandBuffer cb, VkPipeline p, VkPipelineLayout l, VkImageView view, VkImageLayout lay,
                          const float nits[4]) {
    VkDescriptorSet ds = vk_alloc_set(hdr_pres_dsl);
    VkDescriptorImageInfo ii = {hdr_pres_sampler, view, lay};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
                              .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                              .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vk_dyn_forget();
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, l, 0, 1, &ds, 0, NULL);
    rec_CmdPushConstants(cb, l, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, nits);
    rec_CmdDraw(cb, 3, 1, 0, 0);
}

static void hdr_ui_pass_draw(VkCommandBuffer cb, VkImageView src, VkImageView ui, const float nits[4]) {
    VkDescriptorSet ds = vk_alloc_set(hdr_ui_dsl);
    VkDescriptorImageInfo ii[2] = {
        {hdr_pres_sampler, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {hdr_pres_sampler, ui, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet w[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1,
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[1]}};
    rec_UpdateDescriptorSets(2, w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, hdr_ui_pipe);
    vk_dyn_forget();
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, hdr_ui_layout, 0, 1, &ds, 0, NULL);
    rec_CmdPushConstants(cb, hdr_ui_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, nits);
    rec_CmdDraw(cb, 3, 1, 0, 0);
}

// After the game's frame, the float picture in hdr_game_images[i] into the HDR10 swapchain. menu: g_vk.sc_images[i]
// holds the overlay menu (premultiplied sRGB over a clear 0) and is blended on the sRGB curve at the UI white before PQ.
static void hdr_game_write(VkCommandBuffer cb, uint32_t i, bool menu) {
    if (!hdr_present_init()) {
        image_barrier(cb, hdr_sc_images[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        return;
    }
    image_barrier(cb, hdr_game_images[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (menu) image_barrier(cb, g_vk.sc_images[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    image_barrier(cb, hdr_sc_images[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = hdr_sc_views[i],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    float nits[4];
    vk_hdr_nits(&nits[0], &nits[1], &nits[2]);  // peak, game white, UI white: .z scale, .w final cap
    nits[3] = nits[0];  // the display peak is the final cap for every element: scene, flashes, particles, menu
    static int logged;
    if (!logged++) LOG("[hdr] present: paper white %.0f nits, peak %.0f nits (final cap)\n", nits[2], nits[0]);
    if (menu) hdr_ui_pass_draw(cb, hdr_game_views[i], g_vk.sc_views[i], nits);
    else hdr_pass_draw(cb, hdr_pq_pipe, hdr_pq_layout, hdr_game_views[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, nits);
    rec_CmdEndRendering(cb);
    vk_dyn_forget();
    image_barrier(cb, hdr_sc_images[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
}

// Frame generation with HDR (exec.c vk_fg_generate): the game's float picture (linear, 1.0 the UI white) into an
// A2B10G10R10 image in PQ, as HDR10 carries it, and the frames made back to float (decode). src and dst the same
// size, both in VK_IMAGE_LAYOUT_GENERAL. false: the passes are unavailable.
bool vk_hdr_pq_pass(VkCommandBuffer cb, VkImageView src, VkImageView dst, uint32_t w, uint32_t h, bool decode) {
    if (!hdr_present_init()) return false;
    const char *fs = decode ? k_hdr_fg_dec_fs : k_hdr_fg_enc_fs;
    VkFormat fmt = decode ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    VkPipeline *pipe = decode ? &hdr_fg_dec_pipe : &hdr_fg_enc_pipe;
    if (!*pipe) *pipe = hdr_fullscreen_pipe(fs, false, fmt);
    if (!*pipe) return false;
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dst,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkExtent2D ext = {w, h};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, ext}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, ext};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    float nits[4];
    vk_hdr_nits(&nits[0], &nits[1], &nits[2]);
    nits[3] = 0;
    hdr_pass_draw(cb, *pipe, hdr_pq_layout, src, VK_IMAGE_LAYOUT_GENERAL, nits);
    rec_CmdEndRendering(cb);
    vk_dyn_forget();
    return true;
}

uint64_t g_present_split[6];  // (VK_PROF) acquire, end pass, draw + menu, submit, present, slot wait
typedef struct { uint32_t image; VkSemaphore acquired; bool ok; bool hdr_game, menu; } Frame;
static Frame cur_frame;
// macOS gives a window it has covered completely (another app in front of a fullscreen one, another Space) no more
// drawables: MoltenVK's first submission drawing into the next one waited its full second for it, a 1 s freeze each
// time the game was switched away from. Nothing is drawn to the window while it is covered (as when minimised).
static _Atomic bool window_occluded;  // (set in window_event_log)

// The image the frame is drawn into: the game's float picture for an HDR frame, else the 8-bit window image (game
// frames without a float source: menus, movies, the start screen; it is also where the overlay menu is drawn).
static VkImage frame_image(void) {
    return cur_frame.hdr_game ? hdr_game_images[cur_frame.image] : g_vk.sc_images[cur_frame.image];
}
static VkImageView frame_view(void) {
    return cur_frame.hdr_game ? hdr_game_views[cur_frame.image] : g_vk.sc_views[cur_frame.image];
}
static VkFormat frame_format(void) {
    return cur_frame.hdr_game ? VK_FORMAT_R16G16B16A16_SFLOAT : g_vk.sc_format;
}
VkFormat vk_frame_format(void) { return frame_format(); }
bool vk_frame_hdr(void) { return cur_frame.hdr_game; }

// Acquire the next window image and begin rendering into it (cleared to `clear`). hdr_game: the caller has the game's
// float picture (hdr.c) and draws it into RGBA16F. Returns false when there is nothing to draw into (minimised window).
static bool frame_begin(const float clear[4], bool hdr_game) {
    cur_frame.ok = false;
    cur_frame.hdr_game = false;
    cur_frame.menu = false;
    // (exit) nothing is presented any more, so no image comes back: each acquire would wait its 250 ms with the GPU lock held
    if (atomic_load_explicit(&g_closing, memory_order_acquire)) return false;
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    // minimised (Windows keeps the window's size then, but its surface is 0 x 0: every acquire was out of date)
    bool covered = atomic_load(&window_occluded);
    static bool was_covered;
    if (covered != was_covered) {
        was_covered = covered;
        LOG("[window] %s (frame %llu)\n", covered ? "covered: not drawn to" : "drawn to again", (unsigned long long)renderer_present_count());
    }
    if (!w || !h || (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) || covered) return false;
    uint64_t tp = SDL_GetTicksNS();
    { SW_ZONE("present/wait_room"); present_wait_room(); }
    g_present_split[4] += SDL_GetTicksNS() - tp;
    float white;  // (HDR turned on or off, the window moved to another display, Video > HDR changed)
    bool hdr = hdr_wanted(&white);
    if (g_hdr) g_hdr_white = white;
    // hdr_failed is not final: a Wayland color description can arrive a moment later, and Plasma can turn HDR on
    // with the game open. Either changes the headroom or SDL's HDR flag.
    bool hdr_signal = fabsf(g_hdr_headroom - sc_hdr_headroom) > 0.01f || (g_hdr_display ? 1 : 0) != sc_hdr_display;
    if (!g_vk.swapchain || (uint32_t)w != g_vk.sc_extent.width || (uint32_t)h != g_vk.sc_extent.height ||
        atomic_exchange(&pres_stale, 0) || g_vk.sc_mode != wanted_present_mode() || hdr != (g_hdr || hdr_failed) ||
        (hdr && hdr_signal) || vk_reflex_swapchain_stale())
        recreate_swapchain();
    if (!g_vk.swapchain) return false;
    static int trace = -1;
    if (trace < 0) trace = getenv("SAVAGEWIND_VK_TRACE") != NULL;
    if (trace) LOG("[vk] frame begin %dx%d (swapchain %ux%u)\n", w, h, g_vk.sc_extent.width, g_vk.sc_extent.height);
    slot = (slot + 1) % FRAMES;
    if (!acquire_sem[slot]) acquire_sem[slot] = binary_semaphore();
    uint64_t tw = SDL_GetTicksNS();
    { SW_ZONE("present/slot_wait"); vk_wait_seq(slot_seq[slot]); }
    g_present_split[5] += SDL_GetTicksNS() - tw;
    uint64_t ta = SDL_GetTicksNS();
    VkResult r;
    { SW_ZONE("present/acquire"); r = acquire_image(acquire_sem[slot], &cur_frame.image); }
    g_present_split[0] += SDL_GetTicksNS() - ta;
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain();
        if (!g_vk.swapchain) return false;  // (swapchain_failed: the next frame tries again)
        r = acquire_image(acquire_sem[slot], &cur_frame.image);
    }
    if (r == VK_TIMEOUT) {  // (no image came: acquire_image, #224) this frame is left out, the swapchain made again
        static unsigned timeouts;
        if (timeouts++ < 5 || timeouts % 100 == 0)
            LOG("[vk] no window image within %llu ms (%u times; %s, %s): frame left out, swapchain made again\n",
                (unsigned long long)(ACQUIRE_GIVE_UP_NS / 1000000), timeouts,
                (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) ? "minimised" : "not minimised",
                (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) ? "focused" : "not focused");
        atomic_store(&pres_stale, 1);
        return false;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        static unsigned failed;  // (a few, then every 1000th: one a frame filled the log)
        if (failed++ < 5 || failed % 1000 == 0) LOG("[vk] acquire failed: %d (%u times)\n", r, failed);
        return false;
    }
    cur_frame.acquired = acquire_sem[slot];
    cur_frame.hdr_game = hdr_game && g_hdr && cur_frame.image < hdr_game_count;
    slot_seq[slot] = vk_pending_seq();
    VkCommandBuffer cb = vk_cmd();
    // The window pass reads the game's image, written by an earlier submission's passes: only the full barrier that
    // ends an upload command buffer made those writes visible, when this submission had uploads (validation:
    // READ_AFTER_WRITE on the present draw once the recorder thread changed when they come)
    vk_full_barrier(cb);
    image_barrier(cb, frame_image(), VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = frame_view(),
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                    .clearValue.color.float32 = {clear[0], clear[1], clear[2], clear[3]}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    vk_dyn_forget();
    cur_frame.ok = true;
    return true;
}

bool vk_frame_begin(const float clear[4]) { return frame_begin(clear, false); }

// Passes of their own between vk_frame_begin and vk_frame_end (exec.c post passes): end the window image's
// rendering, and begin it again keeping what was drawn.
void vk_frame_suspend(void) {
    if (cur_frame.ok) rec_CmdEndRendering(vk_cmd());
}
void vk_frame_resume(void) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = frame_view(),
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    vk_dyn_forget();
}

// The overlay menu into the 8-bit window image while the game's float picture is in hdr_game (it is composed after
// the PQ encode at the HUD's white, so the menu keeps its colours).
static void frame_menu_begin(VkCommandBuffer cb) {
    if (!cur_frame.ok || !cur_frame.hdr_game) return;
    rec_CmdEndRendering(cb);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    const float zero[4] = {0, 0, 0, 0};
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                    .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                    .clearValue.color.float32 = {zero[0], zero[1], zero[2], zero[3]}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    vk_dyn_forget();
    cur_frame.menu = true;
}

VkExtent2D vk_frame_extent(void) { return g_vk.sc_extent; }
void *vk_frame_cmd(void) {  // (the start screen's ImGui records into it itself: what was queued before goes first)
    VkCommandBuffer cb = vk_cmd();
    rec_drain();
    return (void *)cb;
}

static void save_window_image(VkCommandBuffer cb, VkSpan *out) {
    uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
    *out = vk_readback((uint64_t)w * h * 4);
    image_barrier(cb, frame_image(), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rg = {.bufferOffset = out->off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {w, h, 1}};
    rec_CmdCopyImageToBuffer(cb, frame_image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out->buf, 1, &rg);
    image_barrier(cb, frame_image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

// The HDR game picture is RGBA16F: 8 bytes a pixel, converted to sRGB for the PNG (linear 1.0 is white) when the
// submission has completed.
static void save_hdr_game_image(VkCommandBuffer cb, VkSpan *out) {
    uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
    *out = vk_readback((uint64_t)w * h * 8);
    image_barrier(cb, hdr_game_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rg = {.bufferOffset = out->off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {w, h, 1}};
    rec_CmdCopyImageToBuffer(cb, hdr_game_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out->buf, 1, &rg);
    image_barrier(cb, hdr_game_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

// End rendering into the window image and present it. shot_path: also save the window image as PNG.
static int frame_kind;  // (frame generation: PRES_GEN / PRES_AFTER_GEN for the next vk_frame_end's present,
static int frame_pos = 1, frame_n = 1;  // its place in the group: present_wait_turn)
static uint64_t frame_rid;  // (NVIDIA Reflex: the game's frame the next vk_frame_end presents, reflex.c; 0: none)
void vk_frame_end(const char *shot_path) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    bool hdr_game = cur_frame.hdr_game;
    rec_CmdEndRendering(cb);
    VkSpan shot = {0};
    if (shot_path) {
        if (hdr_game) save_hdr_game_image(cb, &shot);
        else save_window_image(cb, &shot);
    }
    if (hdr_game) hdr_game_write(cb, cur_frame.image, cur_frame.menu);
    else if (g_hdr) hdr_write(cb, cur_frame.image);
    else image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    uint32_t img = cur_frame.image;
    if (!done_sem[img]) done_sem[img] = binary_semaphore();
    uint64_t seq = vk_pending_seq();
    uint64_t ts = SDL_GetTicksNS();
    { SW_ZONE("present/submit"); vk_submit_extra(cur_frame.acquired, done_sem[img], VK_NULL_HANDLE); }
    if (frame_rid) vk_reflex_submit_end(frame_rid);
    g_present_split[3] += SDL_GetTicksNS() - ts;
    ts = SDL_GetTicksNS();
    bool presented_ok;
    { SW_ZONE("present/queue_present"); presented_ok = present_image(img, done_sem[img], frame_kind, seq, frame_pos, frame_n, frame_rid); }
    if (!presented_ok) recreate_swapchain();
    frame_kind = PRES_PLAIN, frame_pos = frame_n = 1;
    frame_rid = 0;
    g_present_split[4] += SDL_GetTicksNS() - ts;
    cur_frame.ok = false;
    cur_frame.menu = false;
    cur_frame.hdr_game = false;
    if (shot_path) {
        vk_wait_seq(seq);
        uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
        if (hdr_game) {
            _Float16 *hp = shot.ptr;
            uint8_t *px = shot.ptr;
            float mx = 0.0f;
            double sum = 0.0;
            for (uint64_t i = 0; i < (uint64_t)w * h; i++)
                for (int c = 0; c < 3; c++) {
                    float l = (float)hp[i * 4 + c];
                    if (!(l > 0.0f)) l = 0.0f;
                    if (l > mx) mx = l;
                    sum += l;
                    float s = l <= 0.0031308f ? 12.92f * l : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
                    if (s > 1.0f) s = 1.0f;
                    px[i * 4 + c] = (uint8_t)(s * 255.0f + 0.5f);
                }
            LOG("[hdr] float picture: max %.3f (%.0f nits), mean %.3f (%.0f nits)\n", mx, mx * g_hdr_white,
                (float)(sum / ((double)w * h * 3)), (float)(sum / ((double)w * h * 3)) * g_hdr_white);
            for (uint64_t i = 0; i < (uint64_t)w * h; i++) px[i * 4 + 3] = 255;
            vk_save_png(shot_path, px, w, h);
        } else {
            uint8_t *px = shot.ptr;
            bool bgr = g_vk.sc_format == VK_FORMAT_B8G8R8A8_UNORM || g_vk.sc_format == VK_FORMAT_B8G8R8A8_SRGB;
            for (uint64_t i = 0; bgr && i < (uint64_t)w * h; i++) { uint8_t t = px[i * 4]; px[i * 4] = px[i * 4 + 2]; px[i * 4 + 2] = t; }
            for (uint64_t i = 0; i < (uint64_t)w * h; i++) px[i * 4 + 3] = 255;
            vk_save_png(shot_path, px, w, h);
        }
    }
}

// Saved opaque: render targets often keep data in alpha (BOTW's G-buffer), which image viewers turn into black.
void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (rt_save_png(path, rgba, (int)w, (int)h)) LOG("[vk] saved %s (%ux%u)\n", path, w, h);
    else LOG("[vk] saving %s failed\n", path);
}

// ================================================================== game presentation (metal.m backend_present)
// Draws the game's image into the window with the widescreen crop, then the overlay menu.
extern void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]);
void renderer_submit(void);
void renderer_set_scale(float sx, float sy);
void renderer_set_scene_scale(float sx, float sy);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);

static uint64_t frames, total_frames, g_frame_counter;
uint64_t renderer_present_count(void) { return total_frames; }
static uint64_t presented_frames(void) { return total_frames; }
uint64_t vk_frame_counter(void) { return g_frame_counter; }
static float g_shot_crop[4] = {0, 0, 1, 1};
static double last_fps_time;
static NvnTexture *g_last_presented;

const float *vk_shot_crop(void) { return g_shot_crop; }

void backend_present(NvnTexture *t);
void backend_represent(void) {
    if (g_last_presented) backend_present(g_last_presented);
    else SDL_Delay(16);
}

// ---- pipeline pre-warm (exec.c): the first frame that looks like gameplay waits until the pipelines of the list are
// built. When that takes more than a moment, the window shows a bar of how far it is meanwhile (black, the bar a
// third of the width near the bottom; clears only, nothing to compile).
bool vk_pso_wait_needed(void);
bool vk_pso_wait(int ms, float *done);

static void present_progress(float done) {
    static const float black[4] = {0, 0, 0, 1};
    if (!vk_frame_begin(black)) return;
    VkCommandBuffer cb = vk_cmd();
    int32_t w = (int32_t)g_vk.sc_extent.width, h = (int32_t)g_vk.sc_extent.height;
    int32_t bw = w / 3, bh = h / 90 > 4 ? h / 90 : 4, x = (w - bw) / 2, y = h - h / 8;
    int32_t fill = (int32_t)(done * (float)bw);
    struct { VkRect2D r; float c; } parts[3] = {{{{x - 2, y - 2}, {(uint32_t)bw + 4, (uint32_t)bh + 4}}, 0.4f},
                                                {{{x, y}, {(uint32_t)bw, (uint32_t)bh}}, 0.06f},
                                                {{{x, y}, {(uint32_t)(fill > 0 ? fill : 0), (uint32_t)bh}}, 0.85f}};
    for (int i = 0; i < 3; i++) {
        if (!parts[i].r.extent.width || x < 2 || y < 2) continue;
        VkClearAttachment a = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0,
                               .clearValue.color.float32 = {parts[i].c, parts[i].c, parts[i].c, 1}};
        VkClearRect cr = {parts[i].r, 0, 1};
        rec_CmdClearAttachments(cb, 1, &a, 1, &cr);
    }
    static int shot;  // (SAVAGEWIND_PSO_SLOW_MS, exec.c: the first bar frame past a quarter)
    bool save = !shot && done > 0.25f && getenv("SAVAGEWIND_PSO_SLOW_MS");
    if (save) { shot = 1; mkdir("build", 0755); }
    vk_frame_end(save ? "build/pso_wait.png" : NULL);
}

static uint64_t pso_wait(void) {  // ns waited
    if (!vk_pso_wait_needed()) return 0;
    uint64_t t0 = SDL_GetTicksNS();
    float done = 0;
    int bars = 0;
    while (!vk_pso_wait(100, &done))
        if (SDL_GetTicksNS() - t0 > 300000000ull) { present_progress(done); bars++; }
    uint64_t dt = SDL_GetTicksNS() - t0;
    LOG("[pso] frame %llu waited %.0f ms for the pipeline pre-warm (%d frames with the bar)\n", (unsigned long long)total_frames + 1,
        dt / 1e6, bars);
    return dt;
}

// Frame generation (Video > Frame generation; exec.c vk_fg_generate): wanted in play, not over the menus (the pause
// menu's pages, the map, the title screen, the F1 menu), where the picture mostly stands and the game's own frames
// keep its cursor crisp. SAVAGEWIND_FG=0/1/2 (or off/fsr3/dlss) overrides the setting (tests). g_fg_want: FG_FSR3 or
// FG_DLSS, 0 for none; DLSS where NGX can't run it is FSR 3.
extern volatile int g_fg_want;
extern volatile int g_fg_active;  // (framepace.c: the game draws every other presented frame)
int vk_fg_generate(NvnTexture *t, TexBackend *b, TexBackend **gens);
static uint64_t gen_frames;
#ifdef SW_PGO_GENERATE
static void write_runtime_profile(void) {
    extern int __llvm_profile_write_file(void);
    extern void __llvm_profile_reset_counters(void);
    // Snapshots are appended to the file: each holds the counts since the one before (reset after the write), so the
    // merge adds up to exactly the run, not the early frames once for every later snapshot.
    if (__llvm_profile_write_file()) LOG("[pgo] could not write the runtime profile\n");
    else __llvm_profile_reset_counters();
}
// A training run played by hand ends however the window is closed: keep the profile on disk as it goes.
static void pgo_frame(void) {
    static unsigned pgo_frames;
    if (++pgo_frames % 3000 == 0) write_runtime_profile();
}
#else
static void write_runtime_profile(void) {}  // (empty in the normal build: the callers keep the same statements in both builds,
static void pgo_frame(void) {}              // so the profile trained on the instrumented one still fits them)
#endif

static char fg_real_shot[256];  // (SAVAGEWIND_FG_SHOT_AT: the game's frame after a generated one saved)

// Before an effect's contexts are made again (frame generation, framegen.cpp; the FSR 3 / FSR 4 upscalers, fsr3.cpp and
// fsr_api.cpp: the sizes changed, as when the scene's size does at a shop's sell list): the GPU done with what used
// them. The recorder thread makes that call (exec.c fg_run, fsr3_run), in the middle of a frame whose presents the
// translating thread may have queued already, and the present thread waits for that frame's submission
// (rec_wait_submitted), which the recorder makes after this call. Waiting for the present queue to empty, as frame
// generation did, then left both waiting for good: the picture stood still while the window still answered (#952,
// #953). There the recorder waits on the timeline for what it has submitted instead, which covers every frame that used
// the contexts, and leaves the queue to the present thread: the upscalers' vkDeviceWaitIdle used it meanwhile, which
// Vulkan forbids (the device's queues are the caller's alone during that call).
void vk_wait_idle_for_contexts(void) {
    if (rec_on_recorder()) {
        uint64_t seq = rec_submitted();
        VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                  .pSemaphores = &g_vk.timeline, .pValues = &seq};
        for (int s = 1; vkWaitSemaphores(g_vk.dev, &wi, 1000000000ull) == VK_TIMEOUT; s++)
            if (s <= 5) LOG("[vk] the GPU has not finished submission %llu after %d s\n", (unsigned long long)seq, s);
        return;
    }
    vk_present_idle();
    rec_drain();
    vkDeviceWaitIdle(g_vk.dev);
}

// The frame generation the player chose (Video > Frame generation, or SAVAGEWIND_FG), whatever the menus: 0 when off
static int fg_mode(void) {
    static int forced = -2;
    if (forced == -2) {
        const char *e = getenv("SAVAGEWIND_FG");
        forced = !e ? -1 : !strcmp(e, "dlss") ? FG_DLSS : !strcmp(e, "fsr3") ? FG_FSR3 : !strcmp(e, "off") ? FG_OFF : atoi(e);
    }
    int mode = forced >= 0 ? forced : g_settings.frame_gen;
    if (mode <= FG_OFF || mode >= FG_COUNT) return 0;
    // (Video > Advanced > Dynamic resolution measured no net gain from frame generation on this machine: leave it off
    // for the rest of the run. The setting is untouched - a reboot gives it a fresh measurement.)
    if (dynamic_fg_disabled()) return FG_OFF;
    if (g_vk.moltenvk) {  // (MoltenVK can't keep up with it: about 2 fps, #1432)
        static int warned;
        if (!warned++) LOG("[fg] frame generation is off on macOS (MoltenVK)\n");
        return FG_OFF;
    }
    if (mode == FG_DLSS && !frame_gen_available(FG_DLSS)) {
        static int warned;
        if (!warned++) LOG("[fg] NVIDIA DLSS Frame Generation can't run here: AMD FSR 3 instead\n");
        mode = FG_FSR3;
    }
    return mode;
}

static int fg_wanted(void) {
    int mode = fg_mode();
    if (!mode) return 0;
    static int log = -1;
    static uint64_t n;
    if (log < 0) log = getenv("SAVAGEWIND_FG_LOG") != NULL;
    if (log && n++ % 300 == 0)
        LOG("[fg] wanted? title %d menu %d paused %d F1 menu %d\n", framepace_title_ui(), framepace_menu_ui(),
            framepace_paused(), menu_is_open());
    return !framepace_title_ui() && !framepace_menu_ui() && !framepace_paused() && !menu_is_open() ? mode : 0;
}

// The image being presented, for the control endpoint's `shot` (runtime/control_game.c; commands run in this frame).
static TexBackend *ctl_present_tex;
bool control_shot_now(const char *path) {
    extern bool nvn_replay_on(void);  // (objects.c: the frozen frame, drawn again and again)
    extern TexBackend *vk_last_display_drawn(void);  // (exec.c)
    TexBackend *b = nvn_replay_on() && vk_last_display_drawn() ? vk_last_display_drawn() : ctl_present_tex;
    if (!b) return false;
    renderer_save_texture_tex(b, path);
    return true;
}

// The world camera's view matrix (3x4, row-major, as the shaders read it) of the last finished frame, for the control
// endpoint's `camera` (runtime/control_game.c). false: none (motion recording is off, or no scene was drawn).
bool control_camera_view(float view[12]) {
    if (!mvec_enabled()) return false;  // switching TAA off leaves the old camera cached; it no longer follows the game
    const MvecCamera *c = mvec_camera(true);
    if (!c) return false;
    memcpy(view, c->view, 12 * sizeof(float));
    return true;
}

// ---- the boot picture (ui/launcher.mm boot_splash_*): the start screen's background, moving, in the window from the
// game's start until its title screen shows, in place of ~11 s of black (launcher.mm says where they come from). A
// thread draws it while Savage Wind loads and the game has presented nothing (the main thread is busy in boot, then
// waits for events); from the game's first present on, present_locked draws it instead of the game's frames. The
// game's title screen is up ~2.5 s before anything of it shows (its world loads, black): the picture stays until the
// draws a frame have settled (BOOT_SETTLE_NS within 15 % of each other, at least BOOT_MIN_DRAWS: the title's world is
// drawn), then fades into the game's frames over BOOT_FADE_NS. A loading screen (a start straight into the world) ends
// it too, and BOOT_MAX_NS. Off with SAVAGEWIND_HIDDEN (tests) and SAVAGEWIND_NO_BOOT_SPLASH.
void boot_splash_open(void);
bool boot_splash_active(void);
void boot_splash_draw(void *cmd, uint32_t w, uint32_t h, float alpha);
void boot_splash_close(void);
uint64_t vk_draw_total(void);  // (exec.c)
#define BOOT_SETTLE_NS 400000000ull
#define BOOT_FADE_NS 500000000ull
#define BOOT_MAX_NS 30000000000ull
#define BOOT_MIN_DRAWS 20
static bool boot_hold;          // (GPU lock) the picture is up
static float boot_alpha = 1;    // (GPU lock) how much of it (fading out: below 1)
static atomic_bool boot_drawing;  // the thread draws it (until the game's first present)
static uint64_t boot_hold_since, boot_title_at, boot_settled_at, boot_fade_at, boot_draws_last, boot_draws_prev;

static void boot_splash_frame(void) {  // (GPU lock held)
    static const float black[4] = {0, 0, 0, 1};
    vk_end_pass();
    if (!vk_frame_begin(black)) return;
    boot_splash_draw(vk_frame_cmd(), g_vk.sc_extent.width, g_vk.sc_extent.height, 1);
    vk_frame_end(NULL);
}

static int boot_splash_thread(void *arg) {
    (void)arg;
    while (atomic_load(&boot_drawing)) {
        gpu_lock();
        uint64_t t0 = SDL_GetTicksNS();
        if (atomic_load(&boot_drawing)) boot_splash_frame(), start_watch_took(START_PICTURE, SDL_GetTicksNS() - t0);
        gpu_unlock();
        SDL_Delay(16);  // (~60 a second: the picture moves slowly)
    }
    return 0;
}

static bool window_hidden;  // (made hidden: ui_window_init_hidden) until ui_window_show
void ui_window_show(void) {
    if (window && window_hidden && !getenv("SAVAGEWIND_HIDDEN")) {
        SDL_ShowWindow(window);
#ifdef __linux__
        if (g_gamescope_session) atomic_store_explicit(&g_gamescope_hdr, -1, memory_order_release);
#endif
    }
    window_hidden = false;
}

// Before a hidden window's first picture: on Wayland and in gamescope a window that isn't shown gets no pictures. (On the
// others it is shown after it, with something in it.)
void ui_window_show_before_picture(void) {
    bool first = !strcmp(g_video_driver, "wayland");
#ifdef __linux__
    first = first || g_gamescope_session;
#endif
    if (!first || !window_hidden) return;
    ui_window_show();
    SDL_PumpEvents();
}

// (runtime/main.c, before each boot; the main thread) the picture up, and the window shown with it
void boot_splash_start(void) {
    if (!window) return;  // (made later, in ui_run: Linux and macOS)
    if (!getenv("SAVAGEWIND_HIDDEN") && !getenv("SAVAGEWIND_NO_BOOT_SPLASH") && g_settings.boot_picture) {
        gpu_lock();
        boot_splash_open();
        ui_window_show_before_picture();
        boot_hold = true, boot_alpha = 1, boot_hold_since = SDL_GetTicksNS();
        boot_title_at = boot_settled_at = boot_fade_at = boot_draws_prev = 0;
        boot_draws_last = vk_draw_total();
        boot_splash_frame();
        gpu_unlock();
        LOG("[boot] picture up (%.0f ms to make)\n", (SDL_GetTicksNS() - boot_hold_since) / 1e6);
        atomic_store(&boot_drawing, true);
        SDL_Thread *th = SDL_CreateThread(boot_splash_thread, "boot picture", NULL);
        if (th) SDL_DetachThread(th);
        else atomic_store(&boot_drawing, false);
    }
    ui_window_show();
}

static bool boot_held(void) {  // (GPU lock held: present_locked)
    if (!boot_hold) return false;
    atomic_store(&boot_drawing, false);  // (the game presents: the picture goes with its frames now)
    uint64_t now = SDL_GetTicksNS();
    if (boot_fade_at) {  // fading into the game's frames
        boot_alpha = 1.0f - (float)(now - boot_fade_at) / (float)BOOT_FADE_NS;
        if (boot_alpha <= 0) {
            boot_hold = false, boot_alpha = 1;
            LOG("[boot] picture gone %.2f s after the start (frame %llu)\n", (now - boot_hold_since) / 1e9,
                (unsigned long long)total_frames);
        }
        return boot_hold;
    }
    // the draws of the frame before this one
    uint64_t total = vk_draw_total(), d = total - boot_draws_last;
    boot_draws_last = total;
    if (!boot_title_at && framepace_title_ui()) {
        boot_title_at = now;
        LOG("[boot] title screen up %.2f s after the start (frame %llu)\n", (now - boot_hold_since) / 1e9,
            (unsigned long long)total_frames);
    }
    if (boot_title_at) {
        bool steady = d >= BOOT_MIN_DRAWS && boot_draws_prev && d * 100 >= boot_draws_prev * 85 &&
                      d * 85 <= boot_draws_prev * 100;
        if (!steady) boot_settled_at = 0;
        else if (!boot_settled_at) boot_settled_at = now;
        boot_draws_prev = d;
    }
    const char *why = boot_settled_at && now - boot_settled_at > BOOT_SETTLE_NS ? "title screen drawn"
                    : framepace_loading_ui()                                    ? "loading screen"
                    : now - boot_hold_since > BOOT_MAX_NS                       ? "time limit"
                                                                                : NULL;
    if (why) {
        LOG("[boot] picture fading %.2f s after the start (frame %llu, %s, %llu draws a frame)\n",
            (now - boot_hold_since) / 1e9, (unsigned long long)total_frames, why, (unsigned long long)d);
        boot_fade_at = now;
    }
    return boot_hold;
}

// Collectible hints on the map (runtime/collectibles.h collectibles_ground): when they ask, the game image shrunk to
// an eighth (a blit, linear filter) into a small image, copied to a buffer the CPU reads and handed over once its
// submission has completed, a frame or two later: never waited for. Upright, as the screen shows it.
static void collect_ground_failed(VkFormat f) {  // (once per format, and only when the hints ask)
    static VkFormat told;
    if (told != f) told = f, LOG("[vk] collectible hints: the game image (format %d) can't be copied, so the circles keep their usual look on light ground\n", (int)f);
}

static void collect_ground_copy(TexBackend *b) {
    static VkImage img;
    static VkBuffer buf;
    static VmaAllocation img_mem, buf_mem;
    static void *mapped;
    static uint32_t w, h;
    static VkFormat fmt, checked;
    static bool blit_ok, pending;
    static uint64_t seq;
    if (pending) {
        if (vk_completed_seq() < seq) return;
        pending = false;
        vmaInvalidateAllocation(g_vk.vma, buf_mem, 0, VK_WHOLE_SIZE);
        collectibles_ground_put(mapped, (int)w, (int)h);
    }
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || b->samples != 1 || b->width < 64 || b->height < 64)
        return;
    if (checked != b->format) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, b->format, &fp);
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        blit_ok = (fp.optimalTilingFeatures & need) == need;
        checked = b->format;
    }
    if (!collectibles_ground_wanted()) return;
    if (!blit_ok) { collect_ground_failed(b->format); return; }
    // (an sRGB image into an sRGB one: the bytes stay as stored, as in the screenshots)
    VkFormat want = b->format == VK_FORMAT_R8G8B8A8_SRGB || b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_R8G8B8A8_SRGB
                                                                                                 : VK_FORMAT_R8G8B8A8_UNORM;
    uint32_t nw = b->width / 8, nh = b->height / 8;
    if (img && (nw != w || nh != h || want != fmt)) {
        vmaDestroyImage(g_vk.vma, img, img_mem), vmaDestroyBuffer(g_vk.vma, buf, buf_mem);
        img = VK_NULL_HANDLE, buf = VK_NULL_HANDLE;
    }
    VkCommandBuffer cb = vk_cmd();
    if (!img) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = want,
                                .extent = {nw, nh, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &img_mem, NULL) != VK_SUCCESS) {
            img = VK_NULL_HANDLE;
            collect_ground_failed(b->format);
            return;
        }
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)nw * nh * 4,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo bai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                       .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(g_vk.vma, &bi, &bai, &buf, &buf_mem, &info) != VK_SUCCESS) {
            vmaDestroyImage(g_vk.vma, img, img_mem);
            img = VK_NULL_HANDLE;
            collect_ground_failed(b->format);
            return;
        }
        mapped = info.pMappedData, w = nw, h = nh, fmt = want;
        vk_full_barrier(cb);
        vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    bool flip = renderer_origin_lower_left();  // (the game image stored bottom row first: turned upright)
    VkImageBlit r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .dstOffsets = {{0, flip ? (int32_t)h : 0, 0}, {(int32_t)w, flip ? 0 : (int32_t)h, 1}}};
    vk_full_barrier(cb);
    rec_CmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, img, VK_IMAGE_LAYOUT_GENERAL, 1, &r, VK_FILTER_LINEAR);
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    rec_CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &c);
    vk_full_barrier(cb);
    seq = vk_pending_seq(), pending = true;
}

// (the [perf] line) a number from the performance overlay, or "?" where the machine doesn't give it
static const char *perf_num(char b[16], float v) {
    if (v < 0) return "?";
    snprintf(b, 16, "%.0f", v);
    return b;
}

static void present_locked(NvnTexture *t, uint64_t rid) {
    g_last_presented = t;
    TexBackend *b = vk_tex(t, true);
    ctl_present_tex = b;
    b->presented = true;
    uint64_t t0 = SDL_GetTicksNS();
    { SW_ZONE("present/end_pass"); vk_end_pass(); }
    g_present_split[1] += SDL_GetTicksNS() - t0;
    { SW_ZONE("present/collect_ground"); collect_ground_copy(b); }
    t0 += pso_wait();  // (not the acquire's time)
    bool held = boot_held();
    if (start_watch_on()) start_watch_frame(framepace_title_ui(), framepace_loading_ui());
    if (!held && boot_splash_active()) boot_splash_close();  // (the game's own frames from here on)
    // HDR: the game copied its float 10-bit image (linear, HUD included) into the 8-bit image it presents (hdr.c). Use
    // the float source instead, so the picture keeps the tonemap's highlights. The boot picture is SDR and has its own
    // 8-bit pipeline, so HDR waits until it is gone. With frame generation on, it is made from the float picture too
    // (exec.c vk_fg_generate).
    VkImage hsrc = VK_NULL_HANDLE;
    VkFormat hfmt = VK_FORMAT_UNDEFINED;
    uint32_t hw = 0, hh = 0;
    bool hdr_src = g_hdr && !held && vk_hdr_source(b->image, &hsrc, &hfmt, &hw, &hh);
    if (!hdr_src && g_hdr && !held && b->hdr_upgraded) {  // (a game that presents its float image directly)
        hdr_src = true;
        hsrc = b->image, hfmt = b->format, hw = b->width, hh = b->height;
    }

    // The float source as its own backend. Static, so its cached views survive frames; forgotten below when the
    // source changes (resize, reload, reboot: the old view must not be reused for new image memory).
    static TexBackend hb;
    static VkImage hb_image;
    static VkFormat hb_fmt;
    TexBackend *src = b;
    if (hdr_src && (hsrc != hb_image || hfmt != hb_fmt || b->image != hb.image)) {
        hb = *b;
        hb.image = hsrc, hb.format = hfmt, hb.width = hw, hb.height = hh;
        vk_views_forget(&hb);  // (the previous source's cached views must not be reused for the new image)
        hb_image = hsrc, hb_fmt = hfmt;
    }
    if (hdr_src) src = &hb;
    static int hdr_missing, hdr_found_told;
    if (hdr_src) {
        hdr_missing = 0;
        if (!hdr_found_told++) LOG("[hdr] presenting the game's float picture (HDR)\n");
    } else if (g_hdr && !held && ++hdr_missing == 10) {
        LOG("[hdr] HDR10 output, but the game's float picture was not found (the 8-bit copy is shown)\n");
    }
    // Frame generation: the frames between the last one and this (exec.c vk_fg_generate), presented first.
    TexBackend *gens[3];
    int ngen;
    { SW_ZONE("present/frame_gen"); ngen = held ? 0 : vk_fg_generate(t, src, gens); }
    {   // (measuring) SAVAGEWIND_FG_TEST=1: the frames made, not presented
        static int test = -1;
        if (test < 0) test = getenv("SAVAGEWIND_FG_TEST") ? atoi(getenv("SAVAGEWIND_FG_TEST")) : 0;
        if (test == 1) ngen = 0;
    }
    g_fg_active = ngen;
    static const float black[4] = {0, 0, 0, 1};
    bool have;
    { SW_ZONE("present/frame_begin"); have = frame_begin(black, hdr_src); }
    if (hdr_src && !vk_frame_hdr()) {  // (HDR was turned off while the swapchain was remade)
        hdr_src = false;
        src = b;
        ngen = 0;  // (the generated frames are float: for the HDR picture)
    }
    uint64_t nd = SDL_GetTicksNS() - t0;
    if (nd > 30000000) {
        static int warned;
        if (warned++ < 20) LOG("[vk] acquire blocked %llums\n", (unsigned long long)(nd / 1000000));
    }
    if (have) {
        double dw = g_vk.sc_extent.width, dh = g_vk.sc_extent.height;
        // render scale + placement in the window: runtime/nvn/output_scale.c (Video page "Upscaler"). A window that
        // isn't 16:9 shows more of the world (Video > Fill wide screens: the game's views widened, output_scale.c
        // rt_persp), else the game's 16:9 image fitted into it with bars.
        // Fullscreen on a size the display has no mode for (runtime/window_size.c): that size, scaled to the screen.
        OutScale os;
        int iw, ih;
        if (winsize_virtual(&iw, &ih) && (iw != (int)dw || ih != (int)dh)) {
            output_scale(iw, ih, g_settings.wide_view, &os);
            output_scale_fit_source(iw, ih, src->width, src->height, &os);
            output_scale_loading_sides(iw, &os);
            output_scale_screen(dw, dh, iw, ih, &os);
        } else {
            output_scale(dw, dh, g_settings.wide_view, &os);
            output_scale_fit_source(dw, dh, src->width, src->height, &os);
            output_scale_loading_sides(dw, &os);
        }
        double sx = os.sx, sy = os.sy, vx = os.vx, vy = os.vy, vw = os.vw, vh = os.vh;
        float crop[4] = {(float)os.crop[0], (float)os.crop[1], (float)os.crop[2], (float)os.crop[3]};  // (uv origin, size)
        renderer_set_scale((float)sx, (float)sy);
        renderer_set_scene_scale((float)os.scene_sx, (float)os.scene_sy);
        renderer_set_shadow_size(shadow_map_size(total_frames + 1));
        if (held && !boot_fade_at) {  // (the game's frame is still black: the boot picture in its place)
            boot_splash_draw(vk_frame_cmd(), g_vk.sc_extent.width, g_vk.sc_extent.height, 1);
            vk_frame_end(NULL);
            goto presented;
        }
        VkCommandBuffer cb = vk_cmd();
        float pv[8] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
        // (a screenshot is the game's picture: without the loading screen's sides)
        static const float whole[4] = {0, 0, 1, 1};
        memcpy(g_shot_crop, crop[2] > 1 ? whole : crop, sizeof crop);
        uint64_t td = SDL_GetTicksNS();
        // the generated frames, as the game's are (crop, anti-aliasing, menu), then this one: spaced evenly over a frame
        for (int k = 0; k < ngen; k++) {
            vk_present_draw(cb, gens[k], (float)vx, (float)vy, (float)vw, (float)vh, pv);
            bool gmenu = menu_render_needed();
            if (gmenu) rec_drain();  // (ImGui records into cb itself, and may upload its fonts on the queue)
            if (gmenu && hdr_src) frame_menu_begin(cb);  // (as for the game's frame below: the float picture is not its target)
            if (gmenu || !hdr_src) menu_render((void *)cb, g_vk.sc_extent.width, g_vk.sc_extent.height);
            // SAVAGEWIND_FG_SHOT_AT=<frame>,... (counted as SAVAGEWIND_SHOT_AT): the window at two presents in a row
            // from there, each generated frame and the game's after it -> build/frames/window_N_<0|1>_<gen|real>.png
            // (real 0, gen 1, real 1: a generated frame between the two it was made from)
            static const char *gnext;
            static int ginit, gleft;
            static long gat;
            if (!ginit) { ginit = 1; gnext = getenv("SAVAGEWIND_FG_SHOT_AT"); if (gnext) SDL_CreateDirectory("build/frames"); }
            if (!k && !gleft && gnext && *gnext) {  // (a group from its first generated frame)
                extern uint64_t framepace_script_frame(uint64_t presented);
                long at = strtol(gnext, NULL, 10);
                if ((long)framepace_script_frame(total_frames + 1) >= at) {
                    gat = at, gleft = 2;
                    while (*gnext && *gnext != ',') gnext++;
                    if (*gnext == ',') gnext++;
                }
            }
            char gpath[256] = "";
            if (gleft) {  // (more than one generated frame: _gen, _gen2, _gen3)
                char kk[4] = "";
                if (k) snprintf(kk, sizeof kk, "%d", k + 1);
                snprintf(gpath, sizeof gpath, "build/frames/window_%05ld_%d_gen%s.png", gat, 2 - gleft, kk);
                snprintf(fg_real_shot, sizeof fg_real_shot, "build/frames/window_%05ld_%d_real.png", gat, 2 - gleft);
                if (k == ngen - 1) gleft--;
            }
            frame_kind = k ? PRES_AFTER_GEN : PRES_GEN, frame_pos = k, frame_n = ngen;
            vk_frame_end(gpath[0] ? gpath : NULL);
            frame_kind = PRES_AFTER_GEN, frame_pos = ngen, frame_n = ngen;  // (the next generated frame, or the game's)
            gen_frames++;
            perfmon_generated_frame();
            if (!frame_begin(black, hdr_src)) { renderer_submit(); goto presented; }
            cb = vk_cmd();
        }
        { SW_ZONE("present/draw"); vk_present_draw(cb, src, (float)vx, (float)vy, (float)vw, (float)vh, pv); }
        frame_rid = rid;  // (this vk_frame_end presents the game's frame: Reflex's id, reflex.c)
        if (held)  // (fading into the game's title screen: the boot picture over it, less each frame)
            boot_splash_draw(vk_frame_cmd(), g_vk.sc_extent.width, g_vk.sc_extent.height, boot_alpha);
        static long menu_at = -1;
        if (menu_at < 0) menu_at = getenv("SAVAGEWIND_MENU_AT") ? atol(getenv("SAVAGEWIND_MENU_AT")) : 0;
        if (menu_at && (long)total_frames + 1 == menu_at) { extern void menu_test_open(void); menu_test_open(); }
        static long menu_close_at = -1;  // (test: SAVAGEWIND_MENU_CLOSE_AT=<frame> closes it again, as B / Esc)
        if (menu_close_at < 0) menu_close_at = getenv("SAVAGEWIND_MENU_CLOSE_AT") ? atol(getenv("SAVAGEWIND_MENU_CLOSE_AT")) : 0;
        if (menu_close_at && (long)total_frames + 1 == menu_close_at) { extern void menu_test_close(void); menu_test_close(); }
        bool menu = menu_render_needed();
        if (menu) {
            rec_drain();  // (ImGui records into cb itself, and may upload its fonts on the queue)
            if (hdr_src) frame_menu_begin(cb);  // (the float picture is not the menu's target)
            { SW_ZONE("present/menu"); menu_render((void *)cb, g_vk.sc_extent.width, g_vk.sc_extent.height); }
        }
        g_present_split[2] += SDL_GetTicksNS() - td;
        static long win_shot = -1;
        if (win_shot < 0) win_shot = getenv("SAVAGEWIND_WINDOW_SHOT") ? atol(getenv("SAVAGEWIND_WINDOW_SHOT")) : 0;
        bool shot = win_shot && (long)total_frames + 1 == win_shot;
        // SAVAGEWIND_WINDOW_SHOT_AT=<frame>,... (ascending, counted as SAVAGEWIND_SHOT_AT): the window as presented
        // (bars and menus included) -> build/frames/window_N.png
        static const char *wnext;
        static int winit;
        char wpath[256] = "";
        if (!winit) { winit = 1; wnext = getenv("SAVAGEWIND_WINDOW_SHOT_AT"); if (wnext) SDL_CreateDirectory("build/frames"); }
        if (wnext && *wnext && !shot) {
            extern uint64_t framepace_script_frame(uint64_t presented);
            long at = strtol(wnext, NULL, 10);
            if ((long)framepace_script_frame(total_frames + 1) >= at) {
                snprintf(wpath, sizeof wpath, "build/frames/window_%05ld.png", at);
                while (*wnext && *wnext != ',') wnext++;
                if (*wnext == ',') wnext++;
            }
        }
        vk_frame_end(shot ? "build/window.png" : wpath[0] ? wpath : fg_real_shot[0] ? fg_real_shot : NULL);
        fg_real_shot[0] = 0;
        if (shot && getenv("SAVAGEWIND_EXIT_AFTER_SHOT")) { fflush(stderr); _exit(0); }
    } else {
        renderer_submit();
    }
presented:
    g_fg_want = fg_wanted();  // (for the next frame's draws)
    extern void vk_prof_frame(uint64_t frame, uint64_t present_ns);
    vk_prof_frame(total_frames, SDL_GetTicksNS() - t0);
    extern void vk_list_stats_frame(void);
    vk_list_stats_frame();
    tex_track_frame();  // (opt tex_track: switched off, every page read-write again; the [textrack] line every 4 s)
    {   // SAVAGEWIND_FRAME_LOG=1: "[ft] <ms> <frame> <target fps>" at every present (frame time statistics)
        static int ft = -1;
        if (ft < 0) ft = getenv("SAVAGEWIND_FRAME_LOG") != NULL;
        extern int framepace_target(void);
        if (ft) LOG("[ft] %.3f %llu %d\n", SDL_GetTicksNS() / 1e6, (unsigned long long)total_frames, framepace_target());
    }
    frames++;
    total_frames++;
    g_frame_counter++;
    extern void input_frame(uint64_t frame);
    extern uint64_t framepace_script_frame(uint64_t presented);
    uint64_t script_frame = framepace_script_frame(total_frames);  // (SAVAGEWIND_SCRIPT_CLOCK: 30ths of a second)
    input_frame(script_frame);
    pgo_frame();
    {   // SAVAGEWIND_EXIT_AT=<frame> (counted as SAVAGEWIND_INPUT): end the run there
        static long exit_at = -1;
        if (exit_at < 0) exit_at = getenv("SAVAGEWIND_EXIT_AT") ? atol(getenv("SAVAGEWIND_EXIT_AT")) : 0;
        if (exit_at && (long)script_frame >= exit_at) {
            write_runtime_profile();  // (a training run: the scripted exit skips atexit, so the profile is finished here)
            fflush(stderr);
            _exit(0);
        }
    }
    static long slow_ms = -1;
    if (slow_ms < 0) slow_ms = getenv("SAVAGEWIND_SLOW_FRAME_MS") ? atol(getenv("SAVAGEWIND_SLOW_FRAME_MS")) : 0;
    if (slow_ms > 0 && total_frames > 2600) SDL_Delay((Uint32)slow_ms);
    prof_frame(total_frames);  // (the profiler: a new frame starts here, for every thread's events)
    extern void fnprof_frame(uint64_t frame);
    fnprof_frame(total_frames);
    extern void reboot_test_frame(uint64_t frame);  // runtime/main.c (SAVAGEWIND_REBOOT_AT)
    reboot_test_frame(total_frames);
    extern void test_warp_frame(uint64_t frame);  // runtime/services/test_warp.c (SAVAGEWIND_TEST_TIME)
    test_warp_frame(total_frames);
    extern void weather_frame(void);  // runtime/weather.c (Cheats > Weather, `weather`)
    weather_frame();
    extern void blood_moon_frame(void);  // runtime/blood_moon.c (Cheats > Blood moon now, the console's bloodmoon)
    blood_moon_frame();
    extern void fast_travel_frame(void);  // runtime/event_flow.c (Gameplay > Skip fast travel animation)
    fast_travel_frame();
    extern void control_frame(uint64_t frame);  // runtime/control.c (SAVAGEWIND_CONTROL)
    control_frame(total_frames);
    static long shot_every = -1;
    if (shot_every < 0) { const char *e = getenv("SAVAGEWIND_SCREENSHOT_EVERY"); shot_every = e ? atol(e) : 0; }
    extern bool g_debug_frame;
    static long debug_at = -1;
    if (debug_at < 0) { const char *e = getenv("SAVAGEWIND_DEBUG_FRAME"); debug_at = e ? atol(e) : 0; }
    extern volatile int g_debug_frame_request;
    if (g_debug_frame_request) { g_debug_frame_request = 0; debug_at = (long)total_frames + 1; }
    // SAVAGEWIND_DEBUG_FRAMES=<n> (with SAVAGEWIND_DEBUG_FRAME / F9): dump n consecutive frames (build/pass_<frame>_NNN.png)
    static long debug_n = -1;
    if (debug_n < 0) { const char *e = getenv("SAVAGEWIND_DEBUG_FRAMES"); debug_n = e && atol(e) > 1 ? atol(e) : 1; }
    g_debug_frame = debug_at && total_frames >= (uint64_t)debug_at && total_frames < (uint64_t)debug_at + (uint64_t)debug_n;
    if (!g_debug_frame) { extern void vk_pick_report(void); extern void gsnap_cs_check_report(void); vk_pick_report(); gsnap_cs_check_report(); }  // (SAVAGEWIND_DEBUG_PICK)
    {   // SAVAGEWIND_GPUPROF_AT=<frame>[,<frame>...]: GPU time per pass of those frames ("[gpuprof]" in the log)
        extern bool g_gpuprof_frame;
        extern void vk_gpuprof_report(void);
        if (g_gpuprof_frame) { g_gpuprof_frame = false; vk_gpuprof_report(); }
        extern volatile int g_gpuprof_request;  // (runtime/control_prof.c: the `gpuprof` command)
        if (g_gpuprof_request) {
            g_gpuprof_request = 0;
            g_gpuprof_frame = true;
            LOG("[gpuprof] capture of frame %llu (gpuprof command)\n", (unsigned long long)total_frames);
        }
        const char *e = getenv("SAVAGEWIND_GPUPROF_AT");
        for (const char *p = e; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            if (at == (long)total_frames) { g_gpuprof_frame = true; break; }
            if (*p == ',') p++; else break;
        }
    }
    extern void vk_gpu_collect(void);
    vk_gpu_collect();  // (the profiler: GPU time of the submissions that have finished)
    if (g_debug_frame) LOG("===== debug frame %llu =====\n", (unsigned long long)total_frames);
    {   // (testing) SAVAGEWIND_UPSCALE_AT=<frame>:<off|ultra|quality|balanced|performance>,... (ascending): the
        // upscaler from that frame on, as the Video page sets it (A/B of the same view a few frames apart): FSR 1, or
        // FSR 3 with a fsr3- in front of the mode (fsr3-quality); fsr3-native: FSR 3 at the window's size (its native
        // AA: the reference for TAA, which is the same reconstruction)
        static const char *next;
        static int init;
        if (!init) { init = 1; next = getenv("SAVAGEWIND_UPSCALE_AT"); }
        while (next && *next) {
            char *end;
            long at = strtol(next, &end, 10);
            if ((long)total_frames < at) break;
            const char *m = *end == ':' ? end + 1 : end;
            static const char *const names[] = {"ultra", "quality", "balanced", "performance", "ultraperf"};  // (UPQ_*; a later match wins)
            bool f4 = !strncmp(m, "fsr4-", 5), f3 = !strncmp(m, "fsr3-", 5);  // (fsr4-<mode>: AMD FSR 4)
            if (f3 || f4) m += 5;
            int tu = f4 ? UPSCALE_FSR4 : f3 ? UPSCALE_FSR3 : UPSCALE_FSR1;
            g_settings.upscaler = UPSCALE_OFF;
            for (int i = 0; i < 5; i++)
                if (!strncmp(m, names[i], strlen(names[i]))) g_settings.upscaler = tu, g_settings.upscale_quality = i;
            if ((f3 || f4) && !strncmp(m, "native", 6)) g_settings.upscaler = tu, g_settings.upscale_quality = UPQ_NATIVE;
            LOG("[test] frame %llu: upscaler %d mode %d\n", (unsigned long long)total_frames, g_settings.upscaler,
                g_settings.upscale_quality);
            next = strchr(m, ',');
            if (next) next++;
        }
    }
    {   // (testing) SAVAGEWIND_FILTER_AT=<frame>:<anisotropy 0-4>/<sharpening 0-10>,... (ascending): Video >
        // Anisotropic filtering and Sharpening from that frame on (A/B of the same view)
        static const char *next;
        static int init;
        if (!init) { init = 1; next = getenv("SAVAGEWIND_FILTER_AT"); }
        while (next && *next) {
            char *end;
            long at = strtol(next, &end, 10);
            if ((long)total_frames < at) break;
            int a = 0, s = 0;
            if (*end == ':' && sscanf(end + 1, "%d/%d", &a, &s) == 2) {
                g_settings.anisotropy = a;
                g_settings.sharpening = s;
                LOG("[test] frame %llu: anisotropy %d sharpening %d\n", (unsigned long long)total_frames, a, s);
            }
            next = strchr(end, ',');
            if (next) next++;
        }
    }
    {   // (testing) SAVAGEWIND_COLOUR_AT=<frame>:<exposure>/<contrast>/<saturation>/<temperature>/<tint>/<LUT %>/<LUT>,...
        // (ascending; the LUT as the ini names it, may be empty): Video > Colour from that frame on (A/B of one view)
        static const char *next;
        static int init;
        if (!init) { init = 1; next = getenv("SAVAGEWIND_COLOUR_AT"); }
        while (next && *next) {
            char *end;
            long at = strtol(next, &end, 10);
            if ((long)total_frames < at) break;
            Settings *s = &g_settings;
            int k = 0, used = 0;
            if (*end == ':' && sscanf(end + 1, "%d/%d/%d/%d/%d/%d/%n", &s->color_exposure, &s->color_contrast,
                                      &s->color_saturation, &s->color_temperature, &s->color_tint,
                                      &s->color_lut_strength, &used) == 6 && used) {
                const char *l = end + 1 + used;
                while (l[k] && l[k] != ',' && k < (int)sizeof s->color_lut - 1) k++;
                memcpy(s->color_lut, l, (size_t)k);
                s->color_lut[k] = 0;
                LOG("[test] frame %llu: colour %d/%d/%d/%d/%d LUT \"%s\" %d%%\n", (unsigned long long)total_frames,
                    s->color_exposure, s->color_contrast, s->color_saturation, s->color_temperature, s->color_tint,
                    s->color_lut, s->color_lut_strength);
            }
            next = strchr(end, ',');
            if (next) next++;
        }
    }
    {   // SAVAGEWIND_SHOT_AT=<frame>,<frame>,... (ascending): the game image at those frames -> build/frames/frame_N.png
        static const char *next;
        static int init;
        if (!init) { init = 1; next = getenv("SAVAGEWIND_SHOT_AT"); if (next) SDL_CreateDirectory("build/frames"); }
        while (next && *next) {
            long at = strtol(next, (char **)&next, 10);
            if ((long)script_frame < at) { while (next > getenv("SAVAGEWIND_SHOT_AT") && next[-1] != ',') next--; break; }
            if ((long)script_frame >= at) {  // (the script clock can step over a number)
                char path[256];
                snprintf(path, sizeof path, "build/frames/frame_%05ld.png", at);
                renderer_save_texture_tex(b, path);
            }
            if (*next == ',') next++;
        }
    }
    {   // A picture asked for (runtime/hle/photo.c, the free camera's F7; test scripts' `shot`): this game image
        extern char g_window_shot_request[256];
        if (g_window_shot_request[0]) {
            extern void photo_saved(const char *path);  // (hle/photo.c: its own pictures get a notice)
            renderer_save_texture_tex(b, g_window_shot_request);
            photo_saved(g_window_shot_request);
            g_window_shot_request[0] = 0;
        }
    }
    {   // A Camera Rune picture just saved to the album: the one kept at its shutter, in full resolution
        extern const char *photo_album_pending(void);
        extern void photo_album_written(bool ok);
        extern bool renderer_save_album(const char *path);
        const char *path = photo_album_pending();
        if (path) photo_album_written(renderer_save_album(path));
    }
    {   // Ctrl+F12 (runtime/hle/input.c): every other game image -> build/frames/rec_N.png until Ctrl+F12 again
        // (catches flicker too short to see; the saves slow the game down meanwhile)
        extern volatile int g_record_frames;
        static int recording;
        if (g_record_frames != recording) {
            recording = g_record_frames;
            if (recording) SDL_CreateDirectory("build/frames");
            LOG("[shot] recording %s at frame %llu\n", recording ? "on" : "off", (unsigned long long)total_frames);
        }
        if (recording && !(total_frames & 1)) {
            char path[256];
            snprintf(path, sizeof path, "build/frames/rec_%05llu.png", (unsigned long long)total_frames);
            renderer_save_texture_tex(b, path);
        }
    }
    static long shot_from = -1;
    if (shot_from < 0) { const char *e = getenv("SAVAGEWIND_SCREENSHOT_FROM"); shot_from = e ? atol(e) : 0; }
    if (shot_every && total_frames % shot_every == 0 && (long)total_frames >= shot_from) {
        char path[256];
        if (shot_from) SDL_CreateDirectory("build/frames");
        snprintf(path, sizeof path, shot_from ? "build/frames/frame_%05llu.png" : "build/frame_%05llu.png",
                 (unsigned long long)total_frames);
        renderer_save_texture_tex(b, path);
        // a series (SCREENSHOT_FROM) runs on until SAVAGEWIND_WINDOW_SHOT exits
        if (getenv("SAVAGEWIND_EXIT_AFTER_SHOT") && !shot_from) { fflush(stderr); _exit(0); }
    }
    double now = SDL_GetTicks() / 1000.0;
    static double fps_iv = -1, prev_present, max_gap;
    if (fps_iv < 0) fps_iv = getenv("SAVAGEWIND_FPS_INTERVAL") ? atof(getenv("SAVAGEWIND_FPS_INTERVAL")) : 2.0;
    if (prev_present > 0 && now - prev_present > max_gap) max_gap = now - prev_present;
    prev_present = now;
    if (now - last_fps_time >= fps_iv) {
        if (last_fps_time > 0)
            LOG("[vk] t=%.1f frame %llu %.1f fps max %.0fms (%s)\n", now, (unsigned long long)total_frames,
                frames / (now - last_fps_time), max_gap * 1000.0, renderer_stats());
        {   // Video memory over its budget: the driver moves memory out to system RAM, and draws that sample it there
            // crawl. On an MX350 (2 GB) that took a pass seconds after half an hour of play and Windows reset the GPU
            // (#332). Said when it starts and when it ends, with the numbers, so a slow-frame report shows it.
            static bool over;
            uint64_t usage, budget, size;
            vram_device_local(&usage, &budget, &size);
            if (budget && (usage > budget) != over) {
                over = !over;
                LOG("[vram] t=%.1f video memory %s its budget: %llu MB in use of %llu MB (%llu MB on the card)\n", now,
                    over ? "over" : "back under", (unsigned long long)(usage >> 20), (unsigned long long)(budget >> 20),
                    (unsigned long long)(size >> 20));
            }
        }
        {   // Every 10 s, the machine's numbers the performance overlay shows, and the game's video memory. A report of slow
            // frames then tells a GPU at its limit (busy near 100%) from one held back (its clock or power down, hot), the
            // processor's clock falling under a power or heat limit, and video memory running short: one player's frame
            // rate fell by two thirds a minute into play, with the renderer's work per frame the same as before (#1803).
            static double perf_t, perf_t0;
            if (now - perf_t >= 10.0) {
                perf_t = now;
                PerfStats p;
                perfmon_snapshot(&p);
                float cost_all, cost_clock;
                perfmon_sample_cost(&cost_all, &cost_clock);
                uint64_t usage, budget;
                vram_device_local(&usage, &budget, NULL);
                int held, all, dropped;
                vk_heap_copy_chunks(&held, &all, &dropped);
                char b[13][16];
                LOG("[perf] t=%.1f gpu %s%% busy, %s MHz, %s C, %s W, video memory %s of %s MB | cpu %s%% busy (this game %s%%), "
                    "%s MHz, %s C | memory %s of %s MB (this game %s) | this game's video memory %llu MB of %llu MB, heap copy %d "
                    "of %d chunks held (%d let go) | reading these took up to %.1f ms (the processor's clock %.1f)\n",
                    now, perf_num(b[0], p.gpu_pct), perf_num(b[1], p.gpu_clock_mhz), perf_num(b[2], p.gpu_temp_c),
                    perf_num(b[3], p.gpu_power_w), perf_num(b[4], p.vram_used_mb), perf_num(b[5], p.vram_total_mb),
                    perf_num(b[6], p.cpu_total_pct), perf_num(b[7], p.cpu_game_pct), perf_num(b[8], p.cpu_clock_mhz),
                    perf_num(b[9], p.cpu_temp_c), perf_num(b[10], p.ram_used_mb), perf_num(b[11], p.ram_total_mb),
                    perf_num(b[12], p.ram_game_mb), (unsigned long long)(usage >> 20), (unsigned long long)(budget >> 20), held,
                    all, dropped, (double)cost_all, (double)cost_clock);
                // Where a frame's time went since the last line, each part averaged per frame: the render thread inside the
                // game's command lists (with the heap copy's write-watch queries and its waits for the GPU), waits for
                // the recorder thread, the present, and the wait for the frame rate's turn. The game's own threads run
                // beside the lists, so the parts don't add up to the frame: lists near the whole frame mean the render
                // thread sets the pace; little in every part means the game's threads do. The processor's load above
                // can't tell: Windows counts it by samples and misses threads that run in short bursts (#1803 read 3%
                // busy at 70 fps with nothing waiting for the GPU).
                static uint64_t pc0[PC_COUNT], frames0;
                uint64_t pc[PC_COUNT], nf = total_frames - frames0;
                for (int i = 0; i < PC_COUNT; i++) pc[i] = atomic_load_explicit(&g_perfcount[i], memory_order_relaxed);
                if (frames0 && nf) {
                    #define PER_FRAME(k) ((double)(pc[k] - pc0[k]) / 1e6 / (double)nf)
                    LOG("[perf] t=%.1f a frame %.2f ms over %llu frames: command lists %.2f ms (of it the heap copy's look %.2f, "
                        "waits for the GPU %.2f), waits for the recorder %.2f, present %.2f, frame rate's wait %.2f\n",
                        now, (now - perf_t0) * 1000.0 / (double)nf, (unsigned long long)nf, PER_FRAME(PC_EXEC_NS),
                        PER_FRAME(PC_HEAP_LOOK_NS), PER_FRAME(PC_GPU_WAIT_NS), PER_FRAME(PC_REC_WAIT_NS),
                        PER_FRAME(PC_PRESENT_NS), PER_FRAME(PC_PACE_NS));
                    #undef PER_FRAME
                }
                // The game's own threads over the same frames (kernel.c kernel_frame_split): their processor time, counted
                // exactly, and their waits for the four cores they share. Slow frames with little in the line above and
                // little processor time here are threads kept waiting, and these say whether for a core or for the system.
                static KFrameSplit split;
                char sb[512];
                kernel_frame_split(&split, (double)nf, sb, sizeof sb);
                if (frames0 && nf) LOG("[perf] t=%.1f the game's threads in a frame: %s\n", now, sb);
                memcpy(pc0, pc, sizeof pc0);
                frames0 = total_frames, perf_t0 = now;
            }
        }
        if (gen_frames && last_fps_time > 0)
            LOG("[fg] %.1f generated frames/s: %.1f presented\n", gen_frames / (now - last_fps_time),
                (frames + gen_frames) / (now - last_fps_time));
        max_gap = 0;
        frames = 0;
        gen_frames = 0;
        last_fps_time = now;
    }
}

// ================================================================== UI thread
void vk_exec_init(void);
void vk_shaders_init(void);

// exit() from any thread: let the GPU finish, keep the pipeline cache, then end the process without the DLL
// teardown (driver / validation-layer threads can stall it for minutes while the game's threads still run).
// (exit) earliest gate, from the quit path before exit(0) and again in quick_exit_handler: the producers that take no
// GPU lock stop here, so the recorder cannot present a surface the window manager has already destroyed.
static void vk_close_gate(void) {
    if (atomic_exchange_explicit(&g_closing, true, memory_order_acq_rel)) return;  // idempotent
    vk_pso_prewarm_stop();  // (before the GPU lock: a frame waiting for the pre-warm holds it, vk_pso_wait)
    gpu_lock();  // boot_hold is the GPU lock's (boot_held); let go before the waits below
    atomic_store(&boot_drawing, false);
    boot_hold = false;
    gpu_unlock();
    rec_stop_request();
    { extern void nvn_queue_stop(void); nvn_queue_stop(); }
    present_thread_stop();
}

// (exit, GPU lock held, after vk_close_gate) the GPU's work finished, once, then NVIDIA's NGX shut down (ngx) while its
// libraries are whole. On Linux exit() runs one list of exit handlers, newest first, for the game and its libraries,
// and libnvidia-ngx.so.1 and the DLSS library it loads add their own teardown when they load: after
// quick_exit_handler, which ui_window_init registers before the Vulkan instance. So NGX tore itself down first, and
// shutting it down from quick_exit_handler freed its memory again: malloc_printerr in libnvidia-ngx.so.1 or a crash in
// vk_dlss_shutdown at every quit, DLSS on or off (#1589, #1808). The quit path (vk_exit_quiet, before exit) and
// dlss.c's own exit handler, registered once NGX is up, do it before that teardown; quick_exit_handler on Linux never.
static void exit_quiet_locked(bool ngx) {
    static bool quiet;
    if (!quiet) {
        quiet = true;
        vk_present_idle();
        rec_drain();  // the translator owns the recorder ring; rec_drain publishes from here
        rec_stop();   // recorder gone before the device-wide wait
        vkDeviceWaitIdle(g_vk.dev);
    }
    if (ngx) vk_dlss_shutdown();  // (once: it does nothing after)
}

// (exit, GPU lock held, after exit_quiet_locked) the pipeline cache and lists written, once. vkGetPipelineCacheData
// goes through every layer, and on Linux a layer's own teardown runs in exit()'s handler list like NGX's above: Steam's
// fossilize layer, loaded with the instance after quick_exit_handler was registered, was torn down first and aborted
// the exit when the cache was saved from there (#1808, launched from Steam). The quit path saves before exit() now,
// and so does device.c's own exit handler registered after the device (vk_exit_first), before any layer's teardown.
static void exit_save_locked(void) {
    static bool saved;
    if (saved) return;
    saved = true;
    vk_pipeline_cache_save();
    extern void vk_pso_flush(void);
    vk_pso_flush();
    extern void vk_keylog_flush(void);
    vk_keylog_flush();
}

void vk_exit_quiet(void) {
    vk_close_gate();
    if (!g_vk.dev) return;
    gpu_lock();
    exit_quiet_locked(true);
    exit_save_locked();
    gpu_unlock();
}

#ifdef __linux__
static void vk_exit_first(void) { vk_exit_quiet(); }  // (registered once the device is made: see exit_save_locked)
#endif

static void quick_exit_handler(void) {
    static int trace = -1;
    if (trace < 0) trace = getenv("SAVAGEWIND_VK_TRACE") != NULL;
    // (exit) producers that take no GPU lock stop first (vk_close_gate); the NVN queue thread takes the lock per op, so it can't be waited on under it.
    vk_close_gate();
    if (trace) LOG("[vk] exit: waiting for the GPU\n");
    if (g_vk.dev) {
        gpu_lock();
#ifdef __linux__
        exit_quiet_locked(false);  // (NGX's own teardown has run by now: vk_exit_quiet shut NGX down before it)
#else
        exit_quiet_locked(true);
#endif
        if (trace) LOG("[vk] exit: saving the pipeline cache\n");
        exit_save_locked();  // (nothing when the quit path or vk_exit_first saved already)
        gpu_unlock();
    }
    if (trace) LOG("[vk] exit: terminating\n");
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32) || defined(__linux__)
    plat_terminate();
#endif
}

#ifndef _WIN32
// Who closed the game (#1271): SDL turns SIGINT and SIGTERM into a quit event, so a game ended by another program
// (a memory watchdog such as earlyoom, a launcher) logged the same "window closed" as the close button. The signal and
// its sender are kept here, then SDL's own handler runs.
#include <signal.h>
static struct sigaction quit_sig_prev[NSIG];
static volatile sig_atomic_t quit_sig, quit_sig_pid;
static void quit_sig_note(int sig, siginfo_t *si, void *ctx) {
    quit_sig = sig, quit_sig_pid = si ? si->si_pid : 0;
    const struct sigaction *p = &quit_sig_prev[sig];
    if (p->sa_flags & SA_SIGINFO) { if (p->sa_sigaction) p->sa_sigaction(sig, si, ctx); }
    else if (p->sa_handler != SIG_DFL && p->sa_handler != SIG_IGN) p->sa_handler(sig);
    else if (p->sa_handler == SIG_DFL) { signal(sig, SIG_DFL); raise(sig); }
}
static void quit_sig_hook(void) {  // (after SDL_Init: SDL's handlers are in place)
    int sigs[] = {SIGINT, SIGTERM, SIGHUP};
    for (int i = 0; i < 3; i++) {
        struct sigaction sa = {0};
        sa.sa_sigaction = quit_sig_note;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(sigs[i], &sa, &quit_sig_prev[sigs[i]]);
    }
}
#endif

// The quit's source for the log line
static void quit_log(void) {
#ifndef _WIN32
    if (quit_sig) {
        char comm[64] = "", path[64];
        snprintf(path, sizeof path, "/proc/%d/comm", (int)quit_sig_pid);
        FILE *f = quit_sig_pid > 0 ? fopen(path, "r") : NULL;
        if (f) { if (fgets(comm, sizeof comm, f)) comm[strcspn(comm, "\n")] = 0; fclose(f); }
        LOG("window closed (signal %d from process %d%s%s%s)\n", (int)quit_sig, (int)quit_sig_pid, comm[0] ? " " : "", comm,
            quit_sig == SIGTERM ? ": another program ended the game, a memory watchdog or a launcher" : "");
        return;
    }
#endif
    LOG("window closed\n");
}

// SDL's start and the window. Windows can be out of room for a window for a moment (its desktop heap, shared by every
// program's windows; not RAM): "SetProp() failed: Not enough memory resources are available" ended the start of one
// player now and then, after an update or a switch of graphics card, and the next start was fine (#1502). So they are
// tried again for WINDOW_TRY_MS. (SDL's own texts: what Windows adds is in its language. Any other failure is told at
// once.)
#define WINDOW_TRY_MS 15000
static bool window_retry(int tries, uint64_t t0) {
    const char *err = SDL_GetError();
    if (SDL_GetTicks() - t0 >= WINDOW_TRY_MS ||
        (!strstr(err, "SetProp") && !strstr(err, "create window") && !strstr(err, "create Helper Window"))) return false;
    if (tries == 1) LOG("[window] could not be made (%s): trying again for %d s\n", err, WINDOW_TRY_MS / 1000);
    SDL_Delay(250);
    return true;
}
static bool init_sdl(SDL_InitFlags what) {
    uint64_t t0 = SDL_GetTicks();
    for (int tries = 1; !SDL_Init(what); tries++)
        if (!window_retry(tries, t0)) return false;
    return true;
}
static SDL_Window *create_window(SDL_PropertiesID props) {
    uint64_t t0 = SDL_GetTicks();
    SDL_Window *w;
    int tries = 1;
    for (; !(w = SDL_CreateWindowWithProperties(props)); tries++)
        if (!window_retry(tries, t0)) return NULL;
    if (tries > 1) LOG("[window] made at try %d, after %llu ms\n", tries, (unsigned long long)(SDL_GetTicks() - t0));
    return w;
}

void ui_window_init(void) {
    if (window) return;
    atexit(quick_exit_handler);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    settings_load();
#ifdef __linux__
    g_gamescope_session = hdr_env_is_gamescope(getenv("GAMESCOPE_WAYLAND_DISPLAY"), getenv("XDG_CURRENT_DESKTOP"));
    g_gamescope_wsi_status = hdr_linux_gamescope_wsi_status(getenv("ENABLE_GAMESCOPE_WSI"),
                                                            getenv("DISABLE_GAMESCOPE_WSI"));
#endif
    { extern void motion_before_sdl_init(void); motion_before_sdl_init(); }  // (hle/motion.c: Steam Input's hidden pads)
#ifdef _WIN32
    // SDL starts XInput and DirectInput together: on a PC whose DirectInput doesn't start, no XInput controller was
    // found either, without an error (#1615). There DirectInput is left out.
    if (!SDL_GetHint(SDL_HINT_JOYSTICK_DIRECTINPUT) && !plat_directinput_works()) {
        LOG("[input] DirectInput doesn't start on this PC: controllers without it (XInput)\n");
        SDL_SetHint(SDL_HINT_JOYSTICK_DIRECTINPUT, "0");
    }
#endif
    if (!init_sdl(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) FATAL("SDL_Init: %s\n", SDL_GetError());
#ifndef _WIN32
    quit_sig_hook();
#endif
    // Video > Window size (runtime/window_size.c: pixels; SDL's window size is pixels / the display's pixel density)
    winsize_refresh_start();
    WinSize ws = winsize_effective(false);
    // made on Video > Monitor's display (the primary one: Automatic; test windows too)
    bool test = getenv("SAVAGEWIND_WINDOW") || getenv("SAVAGEWIND_HIDDEN");
    SDL_DisplayID disp = test ? 0 : (SDL_DisplayID)winsize_start_display();
    const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(disp ? disp : SDL_GetPrimaryDisplay());
    float density = dm && dm->pixel_density > 0 ? dm->pixel_density : 1;
    int win_w = (int)lroundf(ws.w / density), win_h = (int)lroundf(ws.h / density);
    if (winsize_config_active())  // (Savage Wind Configuration: made at its own window size, not the game's)
        winsize_config_size(disp ? disp : SDL_GetPrimaryDisplay(), &win_w, &win_h, NULL, NULL);
    if (getenv("SAVAGEWIND_WINDOW")) sscanf(getenv("SAVAGEWIND_WINDOW"), "%dx%d", &win_w, &win_h);
    SDL_WindowFlags wflags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (getenv("SAVAGEWIND_HIDDEN") || window_hidden) wflags |= SDL_WINDOW_HIDDEN;
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Savage Wind");
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, win_w);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, win_h);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, (Sint64)wflags);
    if (disp) {
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, (Sint64)SDL_WINDOWPOS_CENTERED_DISPLAY(disp));
        SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, (Sint64)SDL_WINDOWPOS_CENTERED_DISPLAY(disp));
    }
    window = create_window(props);
    SDL_DestroyProperties(props);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    {
        const char *vd = SDL_GetCurrentVideoDriver();
        snprintf(g_video_driver, sizeof g_video_driver, "%s", vd && *vd ? vd : "unknown");
        LOG("[window] video driver %s\n", g_video_driver);
    }
    rt_window_icon(window);
    // the Fullscreen setting applies from the start screen on (not only once the game runs); test windows stay windows
    winsize_apply(window);
    create_instance();
    if (!SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)) FATAL("SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
    pick_device();
    create_device();
    create_swapchain();
    vk_exec_init();
    vk_shaders_init();
}

SDL_Window *ui_window(void) { return window; }

// (runtime/main.c: a start straight into the game) the window made hidden, shown with the boot picture's first frame
void ui_window_init_hidden(void) {
    if (!window) window_hidden = true;
    ui_window_init();
}

// (savagewind setup and savagewind shaders, which have no window of their own) the device, made hidden, when there is
// a display to make it on. The precompile translates for it (exec.c vk_translator_setup: the global memory switches)
// and builds its pipelines on it, and its status is read against it. false: no display (the device stays unmade).
bool ui_window_init_cli(void) {
    if (window) return true;
    if (!SDL_Init(SDL_INIT_VIDEO)) return false;
    ui_window_init_hidden();
    return true;
}

void vk_wait_ready(void) {  // (a guest thread: the window and device are the main thread's, ui_run)
    while (!atomic_load(&ui_ready)) SDL_Delay(1);
}

void backend_init(void) {
    vk_wait_ready();
    LOG("[vk] %s, swapchain %ux%u\n", g_vk.props.deviceName, g_vk.sc_extent.width, g_vk.sc_extent.height);
}

// ---- in-place reboot (runtime/main.c teardown; main thread, guest threads stopped)
void backend_reset(void) {
    if (!g_vk.dev) return;
    vk_present_idle();
    rec_drain();
    vkDeviceWaitIdle(g_vk.dev);
    extern void vk_textures_reset(void);
    extern void vk_exec_reset(void);
    vk_textures_reset();
    vk_exec_reset();
    g_last_presented = NULL;
}
void backend_guest_memory_reset(void) {}  // (exec.c: the next SetHeapSize maps the heap again, or it is imported on first use)
void backend_clear_window(void) {
    static const float black[4] = {0, 0, 0, 1};
    if (g_vk.dev && vk_frame_begin(black)) vk_frame_end(NULL);
}

// "[window]" lines for what the window went through (focus, minimised, restored, hidden behind another): an exclusive
// fullscreen window that loses the focus is minimised and gives its display mode back (#224)
static void window_event_log(const SDL_Event *e) {
#ifdef __APPLE__
    if (e->type == SDL_EVENT_WINDOW_OCCLUDED) atomic_store(&window_occluded, true);
    else if (e->type == SDL_EVENT_WINDOW_EXPOSED || e->type == SDL_EVENT_WINDOW_SHOWN || e->type == SDL_EVENT_WINDOW_RESTORED ||
             e->type == SDL_EVENT_WINDOW_FOCUS_GAINED)
        atomic_store(&window_occluded, false);
#endif
    const char *what = NULL;
    switch (e->type) {
    case SDL_EVENT_WINDOW_FOCUS_GAINED: what = "focus gained"; break;
    case SDL_EVENT_WINDOW_FOCUS_LOST: what = "focus lost"; break;
    case SDL_EVENT_WINDOW_MINIMIZED: what = "minimised"; break;
    case SDL_EVENT_WINDOW_RESTORED: what = "restored"; break;
    case SDL_EVENT_WINDOW_OCCLUDED: what = "occluded"; break;
    case SDL_EVENT_WINDOW_ENTER_FULLSCREEN: what = "entered fullscreen"; break;
    case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN: what = "left fullscreen"; break;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED: what = "close requested (its close button, Alt+F4 or the desktop)"; break;
    default: return;
    }
    static unsigned n;  // (a few hundred: a window that flickers between states doesn't fill the log)
    if (n++ >= 400) return;
    if (start_watch_on()) LOG("[window] %s (%.2f s after the start)\n", what, start_watch_s());
    else LOG("[window] %s (frame %llu)\n", what, (unsigned long long)total_frames);
}

// One window event (the main thread's loop, ui_run).
static void ui_event(const SDL_Event *e) {
    static int evlog = -1;  // (debug) SAVAGEWIND_EVENT_LOG=1: every 2 s, the window loop's events by type
    if (evlog < 0) evlog = getenv("SAVAGEWIND_EVENT_LOG") != NULL;
    if (evlog) {
        static uint32_t types[64], counts[64], loops;
        static uint64_t at;
        int i = 0;
        while (i < 63 && types[i] && types[i] != e->type) i++;
        types[i] = e->type, counts[i]++, loops++;
        if (SDL_GetTicks() - at >= 2000) {
            LOG("[events] %u in %llu ms:", loops, (unsigned long long)(SDL_GetTicks() - at));
            for (int k = 0; k < 64 && types[k]; k++) LOG(" %#x:%u", types[k], counts[k]), counts[k] = 0;
            LOG("\n");
            loops = 0, at = SDL_GetTicks();
        }
    }
    if (e->type == SDL_EVENT_QUIT) {
        quit_log();
        extern void tilinkbeats_shutdown(void);  // runtime/tilinkbeats.c: the radio's browser window closes
        tilinkbeats_shutdown();
        extern void dualsense_speaker_shutdown(void);  // runtime/hle/dualsense_speaker.c: reset speaker HID routing
        dualsense_speaker_shutdown();
        vk_exit_quiet();  // stop producers, finish the GPU's work and shut NGX down before exit(0) (#1808)
        exit(0);
    }
    window_event_log(e);
    if (input_user_blocked(e)) return;
    input_pointer_event(e);
    if (menu_handle_event(e)) return;
    input_handle_event(e);
}

// No frame for HANG_WATCH_MS while the window still runs (#952: the picture stopped selling to a merchant, the
// window still took focus and the mouse): what each of the game's threads waits for goes to the log, once
// per stop, so a player's log shows where it hung. SAVAGEWIND_HANG_WATCH=<seconds>, 0 off.
static void hang_watch(void) {
    static int watch_s = -1;
    static uint64_t seen = ~0ull, since;
    static bool dumped;
    if (watch_s < 0) watch_s = getenv("SAVAGEWIND_HANG_WATCH") ? atoi(getenv("SAVAGEWIND_HANG_WATCH")) : 10;
    uint64_t now = SDL_GetTicks();
    bool shown = !(SDL_GetWindowFlags(window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED));
    if (total_frames != seen || !shown) seen = total_frames, since = now, dumped = false;
    else if (watch_s > 0 && !dumped && total_frames > 300 && now - since >= (uint64_t)watch_s * 1000) {
        dumped = true;
        LOG("[hang-watch] no frame for %d s (frame %llu): the game's threads\n", watch_s, (unsigned long long)total_frames);
        extern void kernel_dump_threads_try(void);  // runtime/kernel.c
        kernel_dump_threads_try();
    }
    if (watch_s > 0 && start_watch_tick()) {  // (no title screen yet, #1991)
        LOG("[start] no title screen %.0f s after the start: the game's threads\n", start_watch_s());
        extern void kernel_dump_threads_try(void);
        kernel_dump_threads_try();
    }
    // A save still going after 20 s with the game running (#1899): the same, once for each
    static uint64_t save_seen;
    uint64_t save = kernel_save_since();
    if (save != save_seen && save_seen) LOG("[save-watch] that save ended\n"), save_seen = 0;
    if (watch_s > 0 && save && !save_seen && plat_now_ns() - save >= 20000000000ull) {
        save_seen = save;
        LOG("[save-watch] a save has been going for 20 s (frame %llu): the game's threads\n", (unsigned long long)total_frames);
        extern void kernel_dump_threads_try(void);
        kernel_dump_threads_try();
    }
}

int ui_run(void) {
    ui_window_init();
    ui_window_show();  // (made hidden for a boot picture that couldn't be shown)
    input_focus_update(window);
    atomic_store(&ui_ready, true);
    for (;;) {
        if (rt_reboot_requested()) return rt_reboot_requested();  // (runtime/main.c tears the game down)
        SDL_Event e;
        int poll_ms = OPT_VAL(WINDOW_POLL);
        if (poll_ms > 0) {
            // Every poll_ms the events that came meanwhile (SDL_PollEvent pumps once, then hands out the queue), then
            // the window requests. SDL_WaitEventTimeout polls every millisecond while a controller is open, and each
            // event woke the loop too: with the Deck's controller (its motion sensors, sticks) that was ~1,600 wake-ups
            // a second, each a pump of X11, D-Bus and the controller. Its reports come every 4 ms anyway.
            uint64_t t0 = SDL_GetTicksNS();
            for (int n = 0; n < 4096 && SDL_PollEvent(&e); n++) ui_event(&e);
            menu_apply_window_requests(window);
            extern void input_mouse_update(SDL_Window *w);  // runtime/hle/input.c: hold the cursor while the game has it
            input_mouse_update(window);
            uint64_t next = t0 + (uint64_t)poll_ms * 1000000, now = SDL_GetTicksNS();
            hang_watch();
            if (now < next) SDL_DelayNS(next - now);
            continue;
        }
        // at most a frame's time of events, then the window requests: a controller's motion sensors (gyro) send about
        // a thousand updates a second, so the queue may never run empty, and Fullscreen, Window size and Monitor
        // waited for that until the next restart
        uint64_t t0 = SDL_GetTicks();
        while (SDL_GetTicks() - t0 < 16 && SDL_WaitEventTimeout(&e, 16)) ui_event(&e);
        menu_apply_window_requests(window);
        extern void input_mouse_update(SDL_Window *w);  // runtime/hle/input.c: hold the cursor while the game has it
        input_mouse_update(window);
        hang_watch();
    }
}

// (game threads present while others submit; the window loop re-presents)
void backend_present(NvnTexture *t) { backend_present_frame(t, 0); }
// (frame: NVIDIA Reflex's id of the game's frame, reflex.c; 0: none)
void backend_present_frame(NvnTexture *t, uint64_t frame) {
    gpu_lock();
    present_locked(t, frame);
    gpu_unlock();
}

// (g_vk.pipeline_limit: how many vkCreate*Pipelines calls run at once, 0 no limit)
static pthread_mutex_t pipe_create_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pipe_create_cond = PTHREAD_COND_INITIALIZER;
static int pipe_creating;
static void pipe_create_enter(void) {
    pthread_mutex_lock(&pipe_create_lock);
    while (pipe_creating >= g_vk.pipeline_limit) pthread_cond_wait(&pipe_create_cond, &pipe_create_lock);
    pipe_creating++;
    pthread_mutex_unlock(&pipe_create_lock);
}
static void pipe_create_leave(void) {
    pthread_mutex_lock(&pipe_create_lock);
    pipe_creating--;
    pthread_cond_signal(&pipe_create_cond);
    pthread_mutex_unlock(&pipe_create_lock);
}

// Around anything that makes pipelines on g_vk.dev: vk_create_*_pipelines below, and the libraries that make their own
// (ImGui, FSR, XeSS). Not nested (cache_gate.h).
void vk_pipelines_enter(void) { if (g_vk.cache_lock || g_vk.render_lock) cache_gate_enter(&cache_gate); }
void vk_pipelines_leave(void) { if (g_vk.cache_lock || g_vk.render_lock) cache_gate_leave(&cache_gate); }

// (GPU thread) One image for each sample count, as large as the largest pass so far
void vk_dummy_depth(VkCommandBuffer cb, VkRenderingInfo *ri, VkRenderingAttachmentInfo *at, uint32_t samples) {
    static struct { VkImage img; VmaAllocation mem; VkImageView view; uint32_t w, h; } dummy[7];
    int k = 0;
    while (k < 6 && (1u << k) < samples) k++;
    uint32_t w = (uint32_t)ri->renderArea.offset.x + ri->renderArea.extent.width;
    uint32_t h = (uint32_t)ri->renderArea.offset.y + ri->renderArea.extent.height;
    if (w > dummy[k].w || h > dummy[k].h) {
        if (dummy[k].img) {
            vk_defer_view(dummy[k].view);
            vk_defer_image(dummy[k].img, dummy[k].mem);
        }
        if (w > dummy[k].w) dummy[k].w = w;
        if (h > dummy[k].h) dummy[k].h = h;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = DUMMY_DEPTH_FORMAT, .extent = {dummy[k].w, dummy[k].h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = (VkSampleCountFlagBits)(1u << k), .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &dummy[k].img, &dummy[k].mem, NULL));
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = dummy[k].img,
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = DUMMY_DEPTH_FORMAT,
                                    .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &dummy[k].view));
        vk_image_init_layout(cb, dummy[k].img, VK_IMAGE_ASPECT_DEPTH_BIT);
    }
    *at = dummy_depth_attachment(dummy[k].view);
    ri->pDepthAttachment = at;
}

VkResult vk_create_graphics_pipelines(VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, VkPipeline *out) {
    if (g_vk.dummy_depth) for (uint32_t i = 0; i < n; i++) dummy_depth_pipeline(&ci[i]);
    vk_pipelines_enter();
    if (g_vk.pipeline_limit) pipe_create_enter();
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, cache, n, ci, NULL, out);
    if (g_vk.pipeline_limit) pipe_create_leave();
    vk_pipelines_leave();
    return r;
}

VkResult vk_create_compute_pipelines(VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *ci, VkPipeline *out) {
    vk_pipelines_enter();
    if (g_vk.pipeline_limit) pipe_create_enter();
    VkResult r = vkCreateComputePipelines(g_vk.dev, cache, n, ci, NULL, out);
    if (g_vk.pipeline_limit) pipe_create_leave();
    vk_pipelines_leave();
    return r;
}

// (a pipeline the cache was filled with: thrown away while others are made and the cache is copied)
void vk_destroy_pipeline(VkPipeline p) {
    vk_pipelines_enter();
    vkDestroyPipeline(g_vk.dev, p, NULL);
    vk_pipelines_leave();
}

// g_vk.render_lock (record.c): no pipeline is being made while a pass begins
void vk_render_lock(bool on) {
    if (on) while (!cache_gate_copy(&cache_gate, 1000, true)) {}
    else cache_gate_copied(&cache_gate);
}
