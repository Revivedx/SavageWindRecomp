#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE  // (dladdr)
#endif
// NVIDIA DLSS Super Resolution (Video > Upscaler) and Frame Generation (Video > Frame generation) through NGX, loaded
// at run time. No NVIDIA SDK code, header or library is compiled in or linked. The NGX core is the NVIDIA driver's
// own: _nvngx.dll on Windows (HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore) and libnvidia-ngx.so.1 on Linux x86-64.
// The few NGX types, values and parameter names used below are declared here from the SDK's documented interface.
// The libraries the core loads are NVIDIA's own copies, which the setup downloads (dlss_fetch.c): nvngx_dlss.dll and
// nvngx_dlssg.dll next to savagewind.exe on Windows, libnvidia-ngx-dlss.so.310.9.16 on Linux. Linux writes that file
// into the executable's folder when the folder can be written, otherwise the data folder, and tells NGX that folder
// (the Nix store and an AppImage are not writable). Without the library, or without an NVIDIA RTX driver, NGX is not
// loaded and both DLSS choices stay greyed out. There is no Linux build of this on aarch64 here.
//
// NGX's parameter object is a C++ class whose virtual functions are called through its vtable. Windows is MSVC's
// layout: each group of overloads in reverse declaration order. Linux is Itanium's (GCC/Clang): declaration order,
// including the two D3D pointer overloads. vtable_ok checks the layout with a set-then-get round trip before anything
// relies on it. If that fails on Linux, the same order without the two D3D slots is tried once, and if that fails too
// DLSS stays off. The layout is not guessed again while the game runs.
#include "dlss.h"
#include "record.h"
#include "../output_scale.h"
#include "../../dlss_fetch.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../paths.h"
#include "../../settings.h"

#if defined(_WIN32) || (defined(__linux__) && defined(__x86_64__))

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <stdint.h>
#include <unistd.h>
#include <wchar.h>
#endif

// ================================================================== NGX's interface (the SDK's documented ABI)
typedef unsigned NgxResult;  // NVSDK_NGX_Result: 1 success, 0xBAD00000 | n failures
#define NGX_OK(r) (((r) & 0xFFF00000u) != 0xBAD00000u)
#define NGX_VERSION_API 0x15
enum { NGX_FEATURE_SUPERSAMPLING = 1, NGX_FEATURE_FRAMEGENERATION = 11 };
enum { NGX_PERF_MAXPERF = 0, NGX_PERF_BALANCED = 1, NGX_PERF_MAXQUALITY = 2, NGX_PERF_ULTRAPERF = 3, NGX_PERF_ULTRAQUALITY = 4,
       NGX_PERF_DLAA = 5 };
enum { NGX_DLSS_IS_HDR = 1 << 0, NGX_DLSS_MV_LOWRES = 1 << 1 };
// The application id NVIDIA's own DLSS samples use for applications without an NVIDIA-issued id
#define NGX_APP_ID 231313132ull

typedef struct NgxParam NgxParam;
typedef struct NgxHandle NgxHandle;
typedef struct { void *slot[17]; } NgxParamVtbl;
struct NgxParam { const NgxParamVtbl *vt; };
typedef struct {  // NVSDK_NGX_Resource_VK, an image view
    union {
        struct {
            VkImageView view;
            VkImage image;
            VkImageSubresourceRange range;
            VkFormat format;
            unsigned width, height;
        } img;
        struct { VkBuffer buffer; unsigned bytes; } buf;
    } r;
    int type;  // 0 image view, 1 buffer
    bool rw;
} NgxResourceVK;
typedef struct {  // NVSDK_NGX_FeatureCommonInfo
    struct { const wchar_t *const *path; unsigned length; } paths;
    void *internal;
    struct { void *callback; int min_level; bool disable_other_sinks; } logging;
} NgxCommonInfo;
typedef struct {  // NVSDK_NGX_FeatureDiscoveryInfo
    int sdk_version;
    int feature;
    struct {
        int type;  // 0 application id, 1 project id
        union { struct { const char *id; int engine; const char *engine_version; } project; unsigned long long app_id; } v;
    } identifier;
    const wchar_t *data_path;
    const NgxCommonInfo *common;
} NgxDiscoveryInfo;

// Windows _nvngx.dll: Init_Ext2 takes the SDK version, then an optional parameter map (NULL here).
typedef NgxResult (*PFN_Init)(unsigned long long app, const wchar_t *path, VkInstance, VkPhysicalDevice, VkDevice,
                              PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, int version, const NgxParam *);
// Linux libnvidia-ngx.so.1: the app-facing Init takes the proc addresses, then PathListInfo, then the SDK version.
typedef NgxResult (*PFN_InitInfo)(unsigned long long app, const wchar_t *path, VkInstance, VkPhysicalDevice, VkDevice,
                                  PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, const NgxCommonInfo *, int version);
typedef NgxResult (*PFN_ReqExt)(unsigned *ni, const char ***ie, unsigned *nd, const char ***de);
typedef NgxResult (*PFN_FeatDevExt)(VkInstance, VkPhysicalDevice, const NgxDiscoveryInfo *, uint32_t *,
                                    VkExtensionProperties **);
typedef NgxResult (*PFN_FeatReq)(VkInstance, VkPhysicalDevice, const NgxDiscoveryInfo *, void *);
typedef NgxResult (*PFN_Params)(NgxParam **);
typedef NgxResult (*PFN_DestroyParams)(NgxParam *);
typedef NgxResult (*PFN_Create)(VkCommandBuffer, int feature, NgxParam *, NgxHandle **);
typedef NgxResult (*PFN_Evaluate)(VkCommandBuffer, const NgxHandle *, const NgxParam *, void *callback);
typedef NgxResult (*PFN_Release)(NgxHandle *);
// (the core's Shutdown1 writes a count through its second argument without a check: the SDK's library passes one)
typedef NgxResult (*PFN_Shutdown)(VkDevice, unsigned *);

static struct {
#ifdef _WIN32
    HMODULE core;
#else
    void *core;
#endif
    PFN_Init init;
    PFN_InitInfo init_info;
    PFN_ReqExt req_ext;
    PFN_FeatDevExt feat_dev_ext;
    PFN_FeatReq feat_req;
    PFN_Params caps, alloc_params;
    PFN_DestroyParams destroy_params;
    PFN_Create create;
    PFN_Evaluate evaluate;
    PFN_Release release;
    PFN_Shutdown shutdown;
    int tried, loaded;
} N;

typedef void (*SetI)(NgxParam *, const char *, int);
typedef void (*SetU)(NgxParam *, const char *, unsigned);
typedef void (*SetF)(NgxParam *, const char *, float);
typedef void (*SetP)(NgxParam *, const char *, void *);
typedef NgxResult (*GetI)(const NgxParam *, const char *, int *);
typedef NgxResult (*GetU)(const NgxParam *, const char *, unsigned *);
typedef NgxResult (*GetF)(const NgxParam *, const char *, float *);
typedef NgxResult (*GetP)(const NgxParam *, const char *, void **);
// The SDK declares Set(u64), Set(float), Set(double), Set(u32), Set(int), Set(ID3D11Resource *), Set(ID3D12Resource *),
// Set(void *), then the Get overloads in the same order, then Reset. MSVC reverses each group; Itanium keeps this order.
static int S_P, S_D12, S_D11, S_I, S_U32, S_D, S_F, S_U64;
static int G_P, G_D12, G_D11, G_I, G_U32, G_D, G_F, G_U64;
static void slots_msvc(void) {  // reverse declaration order, the Windows core
    S_P = 0; S_D12 = 1; S_D11 = 2; S_I = 3; S_U32 = 4; S_D = 5; S_F = 6; S_U64 = 7;
    G_P = 8; G_D12 = 9; G_D11 = 10; G_I = 11; G_U32 = 12; G_D = 13; G_F = 14; G_U64 = 15;
}
static void slots_itanium(void) {  // declaration order, including the two D3D pointer slots
    S_U64 = 0; S_F = 1; S_D = 2; S_U32 = 3; S_I = 4; S_D11 = 5; S_D12 = 6; S_P = 7;
    G_U64 = 8; G_F = 9; G_D = 10; G_U32 = 11; G_I = 12; G_D11 = 13; G_D12 = 14; G_P = 15;
}
static void slots_itanium_nod3d(void) {  // the same order with those two overloads left out
    S_U64 = 0; S_F = 1; S_D = 2; S_U32 = 3; S_I = 4; S_P = 5;
    G_U64 = 6; G_F = 7; G_D = 8; G_U32 = 9; G_I = 10; G_P = 11;
    S_D11 = S_D12 = G_D11 = G_D12 = 0;
}
static void p_seti(NgxParam *p, const char *n, int v) { ((SetI)p->vt->slot[S_I])(p, n, v); }
static void p_setu(NgxParam *p, const char *n, unsigned v) { ((SetU)p->vt->slot[S_U32])(p, n, v); }
static void p_setf(NgxParam *p, const char *n, float v) { ((SetF)p->vt->slot[S_F])(p, n, v); }
static void p_setp(NgxParam *p, const char *n, void *v) { ((SetP)p->vt->slot[S_P])(p, n, v); }
static bool p_geti(const NgxParam *p, const char *n, int *v) { return NGX_OK(((GetI)p->vt->slot[G_I])(p, n, v)); }
static bool p_getu(const NgxParam *p, const char *n, unsigned *v) { return NGX_OK(((GetU)p->vt->slot[G_U32])(p, n, v)); }
static bool p_getf(const NgxParam *p, const char *n, float *v) { return NGX_OK(((GetF)p->vt->slot[G_F])(p, n, v)); }
static bool p_getp(const NgxParam *p, const char *n, void **v) { return NGX_OK(((GetP)p->vt->slot[G_P])(p, n, v)); }

static const char *result_name(NgxResult r) {
    switch (r) {
    case 0x1: return "success";
    case 0xBAD00001: return "feature-not-supported";
    case 0xBAD00002: return "platform-error";
    case 0xBAD00004: return "feature-not-found";
    case 0xBAD00005: return "invalid-parameter";
    case 0xBAD00007: return "not-initialized";
    case 0xBAD00008: return "unsupported-input-format";
    case 0xBAD0000A: return "missing-input";
    case 0xBAD0000B: return "unable-to-initialize-feature";
    case 0xBAD0000C: return "out-of-date";
    default: return "failure";
    }
}

static bool ok(NgxResult r, const char *what) {
    if (NGX_OK(r)) return true;
    LOG("[dlss] %s: %s (%#x)\n", what, result_name(r), r);
    return false;
}

// ================================================================== loading NGX
static wchar_t g_snippet_dir[1024];  // where NVIDIA's feature libraries are (no trailing slash)
static wchar_t g_data_dir[1024];     // NGX's logs and caches: the data folder

static bool core_symbols(void *h) {
#ifdef _WIN32
#define FN(f, name) N.f = (void *)GetProcAddress((HMODULE)h, name)
#else
#define FN(f, name) N.f = dlsym(h, name)
#endif
    FN(init, "NVSDK_NGX_VULKAN_Init_Ext2");
    FN(init_info, "NVSDK_NGX_VULKAN_Init");
    FN(req_ext, "NVSDK_NGX_VULKAN_RequiredExtensions");
    FN(feat_dev_ext, "NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements");
    FN(feat_req, "NVSDK_NGX_VULKAN_GetFeatureRequirements");
    FN(caps, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
    FN(alloc_params, "NVSDK_NGX_VULKAN_AllocateParameters");
    FN(destroy_params, "NVSDK_NGX_VULKAN_DestroyParameters");
    FN(create, "NVSDK_NGX_VULKAN_CreateFeature");
    FN(evaluate, "NVSDK_NGX_VULKAN_EvaluateFeature");
    FN(release, "NVSDK_NGX_VULKAN_ReleaseFeature");
    FN(shutdown, "NVSDK_NGX_VULKAN_Shutdown1");
#undef FN
    // Init_Ext2 is the entry both drivers actually export with the proc-address arguments. The plain Init on this
    // Linux core takes the SDK version in that slot instead.
    return N.init && N.req_ext && N.caps && N.alloc_params && N.destroy_params && N.create && N.evaluate && N.release;
}

#ifdef _WIN32
// What NGX would load next to savagewind.exe (bit 0: nvngx_dlss.dll, Super Resolution; bit 1: nvngx_dlssg.dll,
// Frame Generation). NGX is loaded only when one is there.
static int dlls_here(void) {
    static int have = -1;
    if (have > 0) return have;  // (a miss is not remembered: Configuration can download the DLLs while running)
    int now = 0;
    DWORD len = GetModuleFileNameW(NULL, g_snippet_dir, 1024);
    if (!len || len >= 1024) return 0;
    while (len && g_snippet_dir[len - 1] != L'\\' && g_snippet_dir[len - 1] != L'/') len--;
    g_snippet_dir[len ? len - 1 : 0] = 0;
    static const wchar_t *const names[2] = {L"nvngx_dlss.dll", L"nvngx_dlssg.dll"};
    for (int i = 0; i < 2; i++) {
        wchar_t p[MAX_PATH + 32];
        _snwprintf(p, MAX_PATH + 32, L"%ls\\%ls", g_snippet_dir, names[i]);
        p[MAX_PATH + 31] = 0;
        if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) now |= 1 << i;
    }
    if (now) have = now;
    return now;
}

static bool try_load_core(const char *path) {
    HMODULE h = LoadLibraryA(path);
    if (!h) {
        LOG("[dlss] cannot load %s (error %lu)\n", path, GetLastError());
        return false;
    }
    if (!core_symbols(h)) {
        LOG("[dlss] the NGX core %s lacks Vulkan entry points\n", path);
        FreeLibrary(h);
        memset(&N, 0, sizeof N);
        N.tried = 1;
        return false;
    }
    N.core = h;
    return true;
}

// (skip_path may be out itself, the registry's core that failed: it is copied first, as out is written each step)
static bool find_driverstore_core(const char *skip_path, char *out, size_t nout) {
    char sysdir[MAX_PATH] = {0}, pattern[MAX_PATH + 64], skip[MAX_PATH + 32] = {0};
    if (skip_path) snprintf(skip, sizeof skip, "%s", skip_path);
    UINT slen = GetSystemDirectoryA(sysdir, MAX_PATH);
    if (!slen || slen >= MAX_PATH) return false;
    snprintf(pattern, sizeof pattern, "%s\\DriverStore\\FileRepository\\nv*", sysdir);
    WIN32_FIND_DATAA fd;
    HANDLE ff = FindFirstFileA(pattern, &fd);
    if (ff == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        snprintf(out, nout, "%s\\DriverStore\\FileRepository\\%s\\_nvngx.dll", sysdir, fd.cFileName);
        if (skip[0] && !_stricmp(out, skip)) continue;
        if (GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES && try_load_core(out)) {
            found = true;
            break;
        }
    } while (FindNextFileA(ff, &fd));
    FindClose(ff);
    return found;
}

static bool core_load(void) {
    if (N.loaded) return true;
    if (!dlls_here()) {
        static int told;
        if (!told++) LOG("[dlss] NVIDIA's DLSS libraries are not next to savagewind.exe (the setup downloads them): DLSS off\n");
        return false;
    }
    if (N.tried) return false;
    N.tried = 1;
    char dir[MAX_PATH] = {0}, path[MAX_PATH + 32] = {0};
    DWORD n = sizeof dir;
    bool have_reg = RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", "FullPath",
                                 RRF_RT_REG_SZ, NULL, dir, &n) == ERROR_SUCCESS;
    if (have_reg) snprintf(path, sizeof path, "%s\\_nvngx.dll", dir);
    else LOG("[dlss] registry NGXCore missing, scanning DriverStore\n");
    if ((!have_reg || !try_load_core(path)) && !find_driverstore_core(have_reg ? path : NULL, path, sizeof path)) {
        LOG("[dlss] no usable NGX core found: DLSS off\n");
        return false;
    }
    const char *data = rt_data_root();
    if (!data || !MultiByteToWideChar(CP_UTF8, 0, data, -1, g_data_dir, (int)(sizeof g_data_dir / sizeof *g_data_dir))) {
        LOG("[dlss] invalid application data path: DLSS off\n");
        return false;
    }
    N.loaded = 1;
    LOG("[dlss] NGX core %s\n", path);
    return true;
}

#else  // Linux x86-64

// The feature library is loaded by the driver core and looks these up in the process. The core does not export
// them; the SDK static library would have, and this build does not link that library. A missing one makes the
// snippet unload. They return NGX's success value. GetDriverVersion is called as (0, 0, pointer).
int NVSDK_NGX_GetDriverVersion(void *a, void *b, unsigned *version) {
    (void)a;
    (void)b;
    if (version) *version = 620u << 16 | 70u;
    return 1;
}
int NVSDK_NGX_VULKAN_Init_Ext1(void) { return 1; }
int NVSDK_NGX_VULKAN_PopulateDeviceParameters_Impl(void) { return 1; }
int NVSDK_NGX_SetRuntimeParamsCallback(void) { return 1; }
int NVSDK_NGX_SetTelemetryCallback(void) { return 1; }
int NVSDK_NGX_SetTelemetryEvaluateCallback(void) { return 1; }

static bool utf8_to_wchar(const char *s, wchar_t *out, size_t cap) {
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && n + 1 < cap) {
        uint32_t cp;
        if (*p < 0x80) cp = *p++;
        else if ((*p & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
            cp = (uint32_t)((*p & 0x1F) << 6 | (p[1] & 0x3F));
            p += 2;
        } else if ((*p & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
            cp = (uint32_t)((*p & 0x0F) << 12 | (p[1] & 0x3F) << 6 | (p[2] & 0x3F));
            p += 3;
        } else if ((*p & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
            cp = (uint32_t)((*p & 0x07) << 18 | (p[1] & 0x3F) << 12 | (p[2] & 0x3F) << 6 | (p[3] & 0x3F));
            p += 4;
        } else return false;
        out[n++] = (wchar_t)cp;
    }
    if (*p) return false;
    out[n] = 0;
    return true;
}

// Bit 0: libnvidia-ngx-dlss.so, Super Resolution. Bit 1: libnvidia-ngx-dlssg.so, frame generation. The setup
// downloads both; each stays off without its own library.
static int dlls_here(void) {
    static int have = -1;
    if (have > 0) return have;  // (a miss is not remembered: Configuration can download the library while running)
    int now = 0;
    char dir[1024];
    if (!dlss_fetch_dir(dir, sizeof dir) || !utf8_to_wchar(dir, g_snippet_dir, sizeof g_snippet_dir / sizeof *g_snippet_dir))
        return 0;
    static const char *const names[2] = {"libnvidia-ngx-dlss.so." DLSS_FETCH_VERSION,
                                         "libnvidia-ngx-dlssg.so." DLSS_FETCH_VERSION};
    for (int i = 0; i < 2; i++) {
        char path[1200];
        snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        if (access(path, R_OK) == 0) now |= 1 << i;
    }
    if (now && have <= 0) LOG("[dlss] feature libraries in %s\n", dir);
    if (now) have = now;
    return now;
}

static bool try_load_core(const char *path) {
    // RTLD_GLOBAL: the feature library is loaded by the core afterwards and resolves NVSDK_NGX_* in it.
    void *h = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        const char *err = dlerror();
        LOG("[dlss] cannot load %s (%s)\n", path, err ? err : "dlopen failed");
        return false;
    }
    if (!core_symbols(h)) {
        LOG("[dlss] the NGX core %s lacks Vulkan entry points\n", path);
        dlclose(h);
        memset(&N, 0, sizeof N);
        N.tried = 1;
        return false;
    }
    N.core = h;
    return true;
}

static bool core_load(void) {
    if (N.loaded) return true;
    if (!dlls_here()) {
        static int told;
        if (!told++)
            LOG("[dlss] NVIDIA's DLSS library is not in the library folder (Savage Wind Configuration downloads it): DLSS off\n");
        return false;
    }
    if (N.tried) return false;
    N.tried = 1;
    const char *path = dlss_fetch_core();
    if (!path || !try_load_core(path)) {
        LOG("[dlss] no usable NGX core (libnvidia-ngx.so.1): DLSS off\n");
        return false;
    }
    const char *data = rt_data_root();
    if (!data || !utf8_to_wchar(data, g_data_dir, sizeof g_data_dir / sizeof *g_data_dir)) {
        LOG("[dlss] invalid application data path: DLSS off\n");
        return false;
    }
    N.loaded = 1;
    LOG("[dlss] NGX core %s\n", path);
    return true;
}

#endif

// ================================================================== extensions (before the instance and the device)
static const char **g_instance_exts, **g_device_exts;
static unsigned g_instance_ext_count, g_device_ext_count;

static void query_extensions(void) {
    static bool done;
    if (done) return;
    done = true;
    if (!core_load()) return;
    unsigned ni = 0, nd = 0;
    const char **ie = NULL, **de = NULL;
    NgxResult r = N.req_ext(&ni, &ie, &nd, &de);
    if (!ok(r, "required extension query")) return;
    g_instance_exts = ie, g_instance_ext_count = ni;
    g_device_exts = de, g_device_ext_count = nd;
    LOG("[dlss] required extensions: %u instance, %u device\n", ni, nd);
}

void vk_dlss_required_instance_extensions(const char ***names, unsigned *count) {
    query_extensions();
    if (names) *names = g_instance_exts;
    if (count) *count = g_instance_ext_count;
}

// NGX's general list, and what frame generation asks for on this GPU besides (VK_KHR_buffer_device_address, where the
// general list has the EXT one: the two can't both be on, and the KHR one is core in Vulkan 1.2, so it replaces it;
// device.c then turns on bufferDeviceAddress). Before the device is made: g_vk.inst and g_vk.phys.
void vk_dlss_required_device_extensions(const char ***names, unsigned *count) {
    query_extensions();
    static const char *merged[32];
    static char fg_names[16][VK_MAX_EXTENSION_NAME_SIZE];
    static unsigned n;
    static bool done;
    if (!done) {
        done = true;
        for (unsigned i = 0; i < g_device_ext_count && n < 32; i++) merged[n++] = g_device_exts[i];
        uint32_t nf = 0;
        VkExtensionProperties *ep = NULL;
        NgxCommonInfo common = {{NULL, 0}, NULL, {NULL, 0, false}};
        const wchar_t *paths[1] = {g_snippet_dir};
        common.paths.path = paths, common.paths.length = 1;
        NgxDiscoveryInfo di = {NGX_VERSION_API, NGX_FEATURE_FRAMEGENERATION, {0, {.app_id = NGX_APP_ID}}, g_data_dir,
                               &common};
        NgxResult r = (dlls_here() & 2) && N.loaded && N.feat_dev_ext && g_vk.inst && g_vk.phys
                           ? N.feat_dev_ext(g_vk.inst, g_vk.phys, &di, &nf, &ep)
                           : 0xBAD00000u;
        if (!NGX_OK(r)) nf = 0;
        // (the driver's core may refuse this query from outside NVIDIA's SDK, as the 617 driver does; what the SDK got
        // from it, 310.9.16 on an RTX 50, is the one below, which Vulkan 1.2 makes core and which that core's general
        // list already has: asked for in its place when the query gives nothing)
        static VkExtensionProperties known = {VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, 1};
        if (!nf && (dlls_here() & 2) && N.loaded) ep = &known, nf = 1;
        for (uint32_t i = 0; i < nf && i < 16 && n < 32; i++) {
            const char *e = ep[i].extensionName;
            bool have = false;
            for (unsigned j = 0; j < n; j++) have |= !strcmp(merged[j], e);
            if (have) continue;
            snprintf(fg_names[i], sizeof fg_names[i], "%s", e);
            if (!strcmp(e, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME)) {
                unsigned k = 0;
                for (unsigned j = 0; j < n; j++)
                    if (strcmp(merged[j], VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME)) merged[k++] = merged[j];
                n = k;
            }
            merged[n++] = fg_names[i];
            LOG("[dlss] frame generation also needs %s\n", e);
        }
    }
    if (names) *names = merged;
    if (count) *count = n;
}

// ================================================================== init
static bool g_initialized, g_ngx_up;
static NgxParam *g_capability_params;  // (NGX's: what this driver and GPU run)
static bool g_available;               // DLSS Super Resolution runs here (RTX)
static bool g_fg_available;            // DLSS Frame Generation runs here (RTX 40 and later)
static int g_fg_max_mult = 2;          // frames on screen for each drawn it makes here (MultiFrameCountMax + 1)

static bool slot_callable(void *fn) {
#ifdef __linux__
    Dl_info info;
    return fn && dladdr(fn, &info);
#else
    (void)fn;
    return true;
#endif
}

static bool vtable_ok(bool log_fail) {
    NgxParam *p = NULL;
    if (!NGX_OK(N.alloc_params(&p)) || !p || !p->vt) return false;
    if (!slot_callable(p->vt->slot[S_I]) || !slot_callable(p->vt->slot[S_U32]) || !slot_callable(p->vt->slot[S_F]) ||
        !slot_callable(p->vt->slot[S_P]) || !slot_callable(p->vt->slot[G_I]) || !slot_callable(p->vt->slot[G_U32]) ||
        !slot_callable(p->vt->slot[G_F]) || !slot_callable(p->vt->slot[G_P])) {
        N.destroy_params(p);
        if (log_fail) LOG("[dlss] NGX parameter slots are not in the core: DLSS off\n");
        return false;
    }
    int i = 0;
    unsigned u = 0;
    float f = 0;
    void *v = NULL;
    p_seti(p, "SavageWind.Test.I", -12345);
    p_setu(p, "SavageWind.Test.U", 4000000000u);
    p_setf(p, "SavageWind.Test.F", 1.25f);
    p_setp(p, "SavageWind.Test.P", (void *)p);
    bool good = p_geti(p, "SavageWind.Test.I", &i) && i == -12345 && p_getu(p, "SavageWind.Test.U", &u) &&
                u == 4000000000u && p_getf(p, "SavageWind.Test.F", &f) && f == 1.25f &&
                p_getp(p, "SavageWind.Test.P", &v) && v == (void *)p;
    N.destroy_params(p);
    if (!good && log_fail) LOG("[dlss] NGX parameter layout check failed (i=%d u=%u f=%g p=%p): DLSS off\n", i, u, f, v);
    return good;
}

#ifndef _WIN32
// (debug) NGX's own log lines (SAVAGEWIND_DLSS_NGX_LOG), from any of its threads, into this one
static void ngx_log(const char *msg, int level, int feature) {
    (void)level, (void)feature;
    size_t len = msg ? strlen(msg) : 0;
    LOG("[ngx] %s%s", msg ? msg : "", len && msg[len - 1] == '\n' ? "" : "\n");
}
#endif

static bool ngx_start(void) {
#ifdef _WIN32
    slots_msvc();
#else
    // This driver's NVSDK_NGX_VULKAN_Init takes the SDK version where the proc-address argument is. Init_Ext2 matches
    // Windows: proc addresses, then the version. On Linux its last pointer is the path list, not a parameter map.
#endif
#ifndef _WIN32
    // The core looks for the feature library in the directory of argv[0], resolved from the current directory, and
    // in any folder named here. rt_paths_init has already moved into the data folder, so a relative launch
    // (./build/savagewind) would miss it; step back to the starting directory for the search. The absolute folder
    // covers a Nix store or an AppImage, which cannot hold the file.
    if (N.feat_req && g_vk.inst && g_vk.phys && g_snippet_dir[0]) {
        NgxCommonInfo common;
        memset(&common, 0, sizeof common);
        const wchar_t *paths[1] = {g_snippet_dir};
        common.paths.path = paths;
        common.paths.length = 1;
        NgxDiscoveryInfo di = {NGX_VERSION_API, NGX_FEATURE_SUPERSAMPLING, {0, {.app_id = NGX_APP_ID}}, g_data_dir,
                               &common};
        unsigned char req[512];
        memset(req, 0, sizeof req);
        N.feat_req(g_vk.inst, g_vk.phys, &di, req);
    }
    char cwd_back[1024];
    bool cwd_moved = false;
    const char *start = rt_start_dir();
    if (start && start[0] && getcwd(cwd_back, sizeof cwd_back) && strcmp(cwd_back, start) && !chdir(start))
        cwd_moved = true;
#endif
#ifndef _WIN32
    NgxCommonInfo path_info;
    memset(&path_info, 0, sizeof path_info);
    const wchar_t *snippet_paths[1] = {g_snippet_dir};
    path_info.paths.path = snippet_paths;
    path_info.paths.length = g_snippet_dir[0] ? 1u : 0u;
    {   // (debug) SAVAGEWIND_DLSS_NGX_LOG=<1|2>: NGX's own log (1 on, 2 verbose) as [ngx] lines
        const char *lv = getenv("SAVAGEWIND_DLSS_NGX_LOG");
        if (lv && atoi(lv) > 0) path_info.logging.callback = (void *)ngx_log, path_info.logging.min_level = atoi(lv);
    }
#endif
    bool inited = ok(N.init(NGX_APP_ID, g_data_dir, g_vk.inst, g_vk.phys, g_vk.dev, vkGetInstanceProcAddr,
                            vkGetDeviceProcAddr, NGX_VERSION_API,
#ifndef _WIN32
                            (NgxParam *)&path_info
#else
                            NULL
#endif
                            ),
                     "init");
#ifndef _WIN32
    if (cwd_moved) chdir(cwd_back);
#endif
    if (!inited) return false;
#ifdef _WIN32
    return vtable_ok(true);
#else
    slots_itanium();
    if (vtable_ok(false)) {
        LOG("[dlss] parameter layout: Itanium\n");
        return true;
    }
    slots_itanium_nod3d();
    if (!vtable_ok(true)) return false;
    LOG("[dlss] parameter layout: Itanium, no D3D slots\n");
    return true;
#endif
}

#ifdef __linux__
// exit() runs one list of exit handlers, newest first, for the game and its libraries. NGX's libraries add their own
// teardown as they load (libnvidia-ngx.so.1 with the instance, its DLSS library when NGX starts or makes a feature),
// after device.c's quick_exit_handler, and shutting NGX down after that teardown freed its memory twice (#1589, #1808).
// Registered after each of those steps, this runs before them: the GPU finished and NGX shut down while it is whole.
void vk_exit_quiet(void);  // (device.c)
static void dlss_at_exit(void) { vk_exit_quiet(); }
static void dlss_exit_first(void) { atexit(dlss_at_exit); }
#else
static void dlss_exit_first(void) {}  // (Windows: a DLL's teardown comes after the program's exit handlers)
#endif

bool vk_dlss_init(void) {
    if (g_ngx_up) return true;
    if (!g_vk.phys || !g_vk.dev) return false;  // (the menu can ask before the device exists)
    if (!dlls_here()) return false;             // (not latched: the file may arrive after the first frame)
    if (g_initialized) return false;
    g_initialized = true;
    if (!core_load()) return false;
    if (!ngx_start()) return false;
    g_ngx_up = true;
    bool caps = ok(N.caps(&g_capability_params), "capabilities") && g_capability_params;
    dlss_exit_first();  // (after NGX's start and its capability query)
    if (!caps) return true;
    int sr = 0, fg = 0, sr_driver = 0, fg_driver = 0;
    g_available = (dlls_here() & 1) && p_geti(g_capability_params, "SuperSampling.Available", &sr) && sr != 0;
    g_fg_available = (dlls_here() & 2) && p_geti(g_capability_params, "FrameGeneration.Available", &fg) && fg == 1;
    p_geti(g_capability_params, "SuperSampling.NeedsUpdatedDriver", &sr_driver);
    p_geti(g_capability_params, "FrameGeneration.NeedsUpdatedDriver", &fg_driver);
    unsigned mfc = 0;
    if (g_fg_available && p_getu(g_capability_params, "DLSSG.MultiFrameCountMax", &mfc) && mfc > 1)
        g_fg_max_mult = mfc + 1 > 4 ? 4 : (int)mfc + 1;  // (Video > Frame generation multiplier: up to 4x)
    LOG("[dlss] Super Resolution %s on %s%s\n", g_available ? "available" : "unavailable", g_vk.props.deviceName,
        sr_driver ? " (the driver needs an update)" : "");
    LOG("[dlss] Frame Generation %s on %s (up to %dx)%s\n", g_fg_available ? "available" : "unavailable",
        g_vk.props.deviceName, g_fg_max_mult, fg_driver ? " (the driver needs an update)" : "");
    return true;
}

static void release_feature(void);

void vk_dlss_shutdown(void) {
    if (!g_initialized) return;
    vk_dlssg_release();
    release_feature();
    unsigned left = 0;
    if (g_ngx_up && N.shutdown && ok(N.shutdown(g_vk.dev, &left), "shutdown")) LOG("[dlss] NGX shut down\n");
    g_ngx_up = g_fg_available = g_available = false;
    g_capability_params = NULL;
    // (g_initialized stays set: only the exit shuts NGX down, and frames the game still draws until the process ends
    //  must not start it again through vk_dlss_available)
}

static NgxResourceVK image_resource(TexBackend *b, VkFormat f, bool rw) {
    static const VkComponentMapping id = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                          VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    VkImageAspectFlags a = b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    NgxResourceVK r;
    memset(&r, 0, sizeof r);
    r.r.img.view = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, 0, 1, id, a);
    r.r.img.image = b->image;
    r.r.img.range = (VkImageSubresourceRange){a, 0, 1, 0, 1};
    r.r.img.format = f;
    r.r.img.width = b->width, r.r.img.height = b->height;
    r.type = 0, r.rw = rw;
    return r;
}

// ================================================================== DLSS Super Resolution (Video > Upscaler)
static NgxParam *g_params;
static NgxHandle *g_feature;
static unsigned g_in_w, g_in_h, g_out_w, g_out_h, g_quality;
static VkFormat g_color_format, g_output_format;
static float g_mv_sx, g_mv_sy;
static bool g_mv_scale_set;
static int g_model;  // (settings dlss_preset it was made with: another one after a visit to the start screen)
static unsigned g_min_w, g_min_h, g_max_w, g_max_h;  // (made for every size between them; g_max_w 0: for g_in_w x g_in_h)
static bool g_dynamic_rejected;  // (NGX refused one feature for every size: one for each size from then on)

void vk_wait_idle_for_contexts(void);  // (device.c)
static void release_feature(void) {  // (the GPU done with it: dlss_run waits, vk_dlss_shutdown comes after the last frame)
    if (g_feature) N.release(g_feature);
    if (g_params) N.destroy_params(g_params);
    g_feature = NULL, g_params = NULL;
    g_in_w = g_in_h = g_out_w = g_out_h = g_quality = 0;
    g_min_w = g_min_h = g_max_w = g_max_h = 0;
    g_color_format = g_output_format = VK_FORMAT_UNDEFINED;
    g_mv_sx = g_mv_sy = 0.0f;
    g_mv_scale_set = false;
}

bool vk_dlss_available(void) {
    if (!g_available) vk_dlss_init();  // (the library may have been downloaded since the device was made)
    return g_available;
}

// The model NGX runs (its render presets). Left to NGX, DLSS 310 picks its transformer models, and for Performance a
// heavier one still: at 4K on an RTX 3060, 5.1 ms a frame in Quality and 11 ms in Performance, against 8.1 ms for the
// whole frame without an upscaler, so DLSS cost frames instead of making them. RTX 20 and 30 cards (no FP8 in their
// tensor cores) get the CNN model, preset E: 2.0 ms in every mode, the frame 6.4 ms in Performance. RTX 40 and later
// get the transformer model K in every mode, not the heavier one NGX picks for Performance.
// SAVAGEWIND_DLSS_PRESET=<n>: another preset for every mode (0: NGX's own choice, 5 E, 11 K).
enum { DLSS_PRESET_DEFAULT = 0, DLSS_PRESET_E = 5, DLSS_PRESET_K = 11 };
static bool dlss_older_rtx(const char *name) {
    static const char *const older[] = {"RTX 20", "RTX 30", "TITAN RTX", "Quadro RTX", "RTX A1", "RTX A2", "RTX A3",
                                        "RTX A4", "RTX A5", "RTX A6", "MX5", "CMP 30"};
    for (unsigned i = 0; i < sizeof older / sizeof *older; i++)
        if (strstr(name, older[i])) return true;
    return false;
}
static void p_dlss_preset(NgxParam *p) {
    static int preset, chosen = -1;
    if (chosen != g_settings.dlss_preset) {
        chosen = g_settings.dlss_preset;
        const char *e = getenv("SAVAGEWIND_DLSS_PRESET");
        if (e) preset = atoi(e);
        else if (g_settings.dlss_preset == DLSS_PRESET_OPT_E) preset = DLSS_PRESET_E;
        else if (g_settings.dlss_preset == DLSS_PRESET_OPT_K) preset = DLSS_PRESET_K;
        else preset = dlss_older_rtx(g_vk.props.deviceName) ? DLSS_PRESET_E : DLSS_PRESET_K;
        LOG("[dlss] model: preset %d (%s)\n", preset,
            e ? "SAVAGEWIND_DLSS_PRESET"
              : g_settings.dlss_preset == DLSS_PRESET_OPT_E ? "CNN (E)"
              : g_settings.dlss_preset == DLSS_PRESET_OPT_K ? "Transformer (K)"
              : preset == DLSS_PRESET_E ? "CNN: an RTX 20 / 30 card" : "transformer");
    }
    if (preset <= DLSS_PRESET_DEFAULT) return;
    static const char *const hints[] = {"DLSS.Hint.Render.Preset.DLAA", "DLSS.Hint.Render.Preset.Quality",
                                        "DLSS.Hint.Render.Preset.Balanced", "DLSS.Hint.Render.Preset.Performance",
                                        "DLSS.Hint.Render.Preset.UltraPerformance", "DLSS.Hint.Render.Preset.UltraQuality"};
    for (unsigned i = 0; i < sizeof hints / sizeof *hints; i++) p_setu(p, hints[i], (unsigned)preset);
}

// One frame's DLSS, as the recorder thread runs it (dlss_run): the images' views made on the queue thread
// (vk_image_view), NGX's calls in the recorder's turn.
typedef struct {
    VkCommandBuffer cb;
    NgxResourceVK color, depth, motion, bias, out;
    bool has_bias;
    unsigned quality;
    float jitter_x, jitter_y, mv_scale_x, mv_scale_y;
    bool reset;
} DlssJob;
static _Atomic int g_failed;  // (a job failed: known to the queue thread a frame late, as FSR 3's)

// The scene's sizes one feature takes for this output, from lo to hi (NVIDIA's DLSS Programming Guide, 3.2.2 Dynamic
// Resolution Support): in Quality, from half the output's size to all of it. False: only the size it is made for.
static bool dlss_sizes(unsigned ow, unsigned oh, unsigned lo[2], unsigned hi[2]) {
    NgxParam *p = g_capability_params;  // (the only map with the callback)
    void *f = NULL;
    if (!p || !p_getp(p, "DLSSOptimalSettingsCallback", &f) || !f) return false;
    p_setu(p, "Width", ow);
    p_setu(p, "Height", oh);
    p_seti(p, "PerfQualityValue", NGX_PERF_MAXQUALITY);
    p_seti(p, "RTXValue", 0);
    return NGX_OK(((NgxResult (*)(NgxParam *))f)(p)) && p_getu(p, "DLSS.Get.Dynamic.Min.Render.Width", &lo[0]) &&
           p_getu(p, "DLSS.Get.Dynamic.Min.Render.Height", &lo[1]) &&
           p_getu(p, "DLSS.Get.Dynamic.Max.Render.Width", &hi[0]) &&
           p_getu(p, "DLSS.Get.Dynamic.Max.Render.Height", &hi[1]) && lo[0] < hi[0] && lo[1] < hi[1];
}

// The recorder thread (or the queue thread, with the recorder off): NGX's feature made again when the sizes, the
// formats or the mode changed, and the frame evaluated
static void dlss_run(void *arg) {
    const DlssJob *j = arg;
    unsigned cw = j->color.r.img.width, ch = j->color.r.img.height, ow = j->out.r.img.width, oh = j->out.r.img.height;
    VkFormat cf = j->color.r.img.format, of = j->out.r.img.format;
    if (!g_available) { atomic_store(&g_failed, 1); return; }
    bool fits = g_max_w ? cw >= g_min_w && ch >= g_min_h && cw <= g_max_w && ch <= g_max_h : g_in_w == cw && g_in_h == ch;
    if (!g_feature || !fits || g_out_w != ow || g_out_h != oh || g_quality != j->quality || g_color_format != cf ||
        g_output_format != of || g_model != g_settings.dlss_preset) {
        if (g_feature) vk_wait_idle_for_contexts();  // (frames in flight still use it)
        release_feature();
        static const int q[] = {NGX_PERF_ULTRAQUALITY, NGX_PERF_MAXQUALITY, NGX_PERF_BALANCED, NGX_PERF_MAXPERF,
                                NGX_PERF_ULTRAPERF};  // (UPQ_*: Ultra Performance's 3.0 is DLSS's own)
        static bool uq_rejected, dlaa_rejected;
        unsigned requested = j->quality < 5 ? j->quality : 1;
        unsigned start = (requested == 0 && uq_rejected) ? 1 : requested;
        // Some driver/NGX combinations reject Ultra Quality at a particular render size. Remember that
        // rejection so dynamic-resolution steps go straight to Quality, and step down without duplicate retries.
        // The scene at the output's size is DLAA, NGX's 1x mode, first (not in Dynamic's one feature, made in Quality).
        // In Dynamic, one feature made for the largest size takes the others too: making it again at every step waited
        // for the GPU, a stutter each time. Sizes under NGX's smallest (2.4x to 3.0x) are made one by one.
        unsigned lo[2], hi[2];
        bool dynamic = j->quality == UPQ_DYNAMIC && !g_dynamic_rejected && dlss_sizes(ow, oh, lo, hi) && cw >= lo[0] &&
                       ch >= lo[1] && cw <= hi[0] && ch <= hi[1];
        int modes[7], nm = 0;
        if (dynamic) modes[nm++] = NGX_PERF_MAXQUALITY;
        if (cw + 1 >= ow && ch + 1 >= oh && !dlaa_rejected) modes[nm++] = NGX_PERF_DLAA;  // (a pixel's rounding)
        for (unsigned m = start; m < (start < 4 ? 4u : 5u); m++) modes[nm++] = q[m];
        bool created = false;
        for (int i = 0; i < nm && !created; i++) {
            int mode = modes[i];
            bool all = dynamic && !i;
            if (!ok(N.alloc_params(&g_params), "allocate parameters")) { atomic_store(&g_failed, 1); return; }
            NgxParam *p = g_params;
            p_setu(p, "CreationNodeMask", 1);
            p_setu(p, "VisibilityNodeMask", 1);
            p_setu(p, "Width", all ? hi[0] : cw);
            p_setu(p, "Height", all ? hi[1] : ch);
            p_setu(p, "OutWidth", ow);
            p_setu(p, "OutHeight", oh);
            p_seti(p, "PerfQualityValue", mode);
            p_seti(p, "DLSS.Feature.Create.Flags", NGX_DLSS_IS_HDR | NGX_DLSS_MV_LOWRES);
            p_seti(p, "DLSS.Enable.Output.Subrects", 0);
            g_model = g_settings.dlss_preset;
            p_dlss_preset(p);
            NgxResult r = N.create(j->cb, NGX_FEATURE_SUPERSAMPLING, p, &g_feature);
            if (NGX_OK(r)) {
                created = true;
                if (all) g_min_w = lo[0], g_min_h = lo[1], g_max_w = hi[0], g_max_h = hi[1];
                static bool made_once;  // (the first: NGX's DLSS library may have loaded just now)
                if (!made_once) made_once = true, dlss_exit_first();
                if (i) LOG("[dlss] NGX mode %d rejected; using fallback NGX mode %d\n", modes[0], mode);
                static int made_logged;  // (the first few: what the scene came in at, and the mode it was made in)
                if (made_logged++ < 16) {
                    LOG("[dlss] made for %ux%u -> %ux%u, NGX mode %d (setting %u)\n", cw, ch, ow, oh, mode, j->quality);
                    if (all) LOG("[dlss] it takes every size from %ux%u to %ux%u\n", lo[0], lo[1], hi[0], hi[1]);
                }
                static bool dlaa_logged;  // (once: it may be made again many times)
                if (mode == NGX_PERF_DLAA && !dlaa_logged) dlaa_logged = true, LOG("[dlss] DLAA (NGX's 1x mode) at %ux%u\n", cw, ch);
            } else {
                if (all) g_dynamic_rejected = true;
                if (mode == NGX_PERF_ULTRAQUALITY) uq_rejected = true;
                if (mode == NGX_PERF_DLAA) dlaa_rejected = true;
                LOG("[dlss] NGX mode %d rejected: %s (%#x)\n", mode, result_name(r), r);
                release_feature();
            }
        }
        if (!created) {
            g_available = false;
            atomic_store(&g_failed, 1);
            return;
        }
        g_in_w = cw; g_in_h = ch; g_out_w = ow; g_out_h = oh;
        g_quality = j->quality; g_color_format = cf; g_output_format = of;
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(j->cb, &di);  // (what making it recorded, before this frame's evaluation reads it; on the recorder: no queuing)
        p_setf(g_params, "Sharpness", 0.0f);
        p_setf(g_params, "DLSS.Pre.Exposure", 1.0f);
        p_setf(g_params, "DLSS.Exposure.Scale", 1.0f);
    }
    NgxResourceVK in_color = j->color, in_depth = j->depth, in_motion = j->motion, in_bias = j->bias, out = j->out;
    NgxParam *p = g_params;
    p_setp(p, "Color", &in_color);
    p_setp(p, "Output", &out);
    p_setu(p, "DLSS.Render.Subrect.Dimensions.Width", cw);
    p_setu(p, "DLSS.Render.Subrect.Dimensions.Height", ch);
    p_setp(p, "Depth", &in_depth);
    p_setp(p, "MotionVectors", &in_motion);
    // (the parameters outlive the frame: a frame without the mask clears the one before's)
    p_setp(p, "DLSS.Input.Bias.Current.Color.Mask", j->has_bias ? &in_bias : NULL);
    p_setf(p, "Jitter.Offset.X", j->jitter_x);
    p_setf(p, "Jitter.Offset.Y", j->jitter_y);
    p_seti(p, "Reset", j->reset ? 1 : 0);
    float sx = j->mv_scale_x == 0.0f ? 1.0f : j->mv_scale_x;  // (NGX takes them in render pixels)
    float sy = j->mv_scale_y == 0.0f ? 1.0f : j->mv_scale_y;
    if (!g_mv_scale_set || sx != g_mv_sx || sy != g_mv_sy) {
        p_setf(p, "MV.Scale.X", sx);
        p_setf(p, "MV.Scale.Y", sy);
        g_mv_sx = sx; g_mv_sy = sy; g_mv_scale_set = true;
    }
    if (!ok(N.evaluate(j->cb, g_feature, p, NULL), "evaluate")) {
        if (g_max_w) g_dynamic_rejected = true;
        vk_wait_idle_for_contexts();
        release_feature();
        atomic_store(&g_failed, 1);
    }
}

// NGX records into cb itself and may wait for the device: like FSR 3, the recorder thread makes the calls, in their
// turn among the commands queued before. Draining the recorder and calling NGX on the queue thread instead cost that
// thread, where it limits the frame rate, the whole recorder backlog each frame (RTX 3060, 1080p Savage: DLSS 3-6 fps
// under FSR 3). Whether it worked is known a frame late: a failure leaves this frame's output undefined and the
// caller falls back from the next one.
bool vk_dlss_apply(VkCommandBuffer cb, TexBackend *color, TexBackend *depth, TexBackend *motion, TexBackend *bias,
                   TexBackend *output, unsigned quality, float jitter_x, float jitter_y, float mv_scale_x,
                   float mv_scale_y, bool reset) {
    if (!g_available || atomic_exchange(&g_failed, 0) || !cb || !color || !depth || !motion || !output ||
        !color->image || !depth->image || !motion->image || !output->image ||
        color->width == 0 || color->height == 0 || output->width == 0 || output->height == 0)
        return false;
    static DlssJob jobs[8];  // (the recorder is never 8 frames behind: a submission a frame waits for it)
    static unsigned nj;
    DlssJob *j = &jobs[nj++ & 7];
    bool has_bias = bias && bias->image && bias->width == color->width && bias->height == color->height;
    *j = (DlssJob){cb, image_resource(color, color->format, false), image_resource(depth, depth->format, false),
                   image_resource(motion, motion->format, false),
                   has_bias ? image_resource(bias, bias->format, false) : (NgxResourceVK){0},
                   image_resource(output, output->format, true), has_bias,
                   quality, jitter_x, jitter_y, mv_scale_x, mv_scale_y, reset};
    if (rec_on()) rec_custom(dlss_run, j);
    else dlss_run(j);
    return true;
}

// ================================================================== DLSS Frame Generation (Video > Frame generation)
// NGX's own frame generation, without Streamline: the frames between the previous call's and this one's (2x: one;
// multi frame generation 3x, 4x: two, three), recorded into the frame's command buffer as AMD FSR 3's is (exec.c
// vk_fg_generate gives both the same inputs; device.c presents and paces them). One feature, made again when a size
// or the final image's format changes.
// NGX records into cb itself: as for Super Resolution (vk_dlss_apply), the recorder thread makes the feature and the
// evaluations in their turn (dlssg_run), from a job the queue thread fills (views, matrices). The feature is let go on
// the queue thread, with the recorder drained and the GPU idle (vk_wait_idle_for_contexts), when a size or the format changes.
void vk_wait_idle_for_contexts(void);  // (device.c)
static NgxHandle *g_fg;        // (the recorder's; let go on the queue thread with the recorder drained)
static NgxParam *g_fg_params;  // (its own map: NGX's maps keep what was set)
static uint32_t g_fg_w, g_fg_h, g_fg_rw, g_fg_rh;  // (queue thread) what the feature is made for
static VkFormat g_fg_format;
static bool g_fg_recomp;       // (queue thread) made with NGX's HUD recomposition
static bool g_fg_dynamic;      // (queue thread) made for a scene whose size changes (Video > Upscaler mode > Dynamic)
static _Atomic int g_fg_failed;  // (from a job, known to the queue thread a frame late) 1: an evaluation, 2: making it

bool vk_dlssg_available(void) { return g_fg_available; }
int vk_dlssg_max_mult(void) { return g_fg_available ? g_fg_max_mult : 2; }

void vk_dlssg_release(void) {
    if (g_fg) N.release(g_fg);
    if (g_fg_params) N.destroy_params(g_fg_params);
    g_fg = NULL, g_fg_params = NULL;
    g_fg_w = g_fg_h = g_fg_rw = g_fg_rh = 0;
    g_fg_format = VK_FORMAT_UNDEFINED;
}

bool vk_dlssg_live(void) { return g_fg_w != 0; }  // (asked for: the recorder makes it in its turn)

// 4x4 matrices, row-major (m[r * 4 + c]), column vectors (exec.c's): o = a b; inverse (false: singular)
static void mul4(const double *a, const double *b, double *o) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            double t = 0;
            for (int k = 0; k < 4; k++) t += a[r * 4 + k] * b[k * 4 + c];
            o[r * 4 + c] = t;
        }
}

static bool inv4(const double *m, double *o) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 8; c++) a[r][c] = c < 4 ? m[r * 4 + c] : c - 4 == r;
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1e-12) return false;
        for (int k = 0; k < 8; k++) { double t = a[c][k]; a[c][k] = a[p][k]; a[p][k] = t; }
        double d = a[c][c];
        for (int k = 0; k < 8; k++) a[c][k] /= d;
        for (int r = 0; r < 4; r++) {
            if (r == c) continue;
            double t = a[r][c];
            for (int k = 0; k < 8; k++) a[r][k] -= t * a[c][k];
        }
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) o[r * 4 + c] = a[r][c + 4];
    return true;
}

// NGX's camera matrix (float[4][4], row-major, a row vector times it: D3D's way, as Streamline's) of m (column
// vectors). SAVAGEWIND_DLSSG_MTX=col hands them over as they are (testing the convention).
static void to_ngx(const double *m, float o[4][4]) {
    static int col = -1;
    if (col < 0) col = getenv("SAVAGEWIND_DLSSG_MTX") && !strcmp(getenv("SAVAGEWIND_DLSSG_MTX"), "col");
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) o[r][c] = (float)(col ? m[r * 4 + c] : m[c * 4 + r]);
}

// The parameters NGX's frame generation reads at each evaluation that Savage Wind leaves at zero: set each time (the
// map keeps what was set before)
static const char *const k_fg_zero_u[] = {
    "DLSSG.ColorBuffersHDR", "DLSSG.DepthInverted", "DLSSG.AutomodeOverrideReset", "DLSSG.NotRenderingGameFrames",
    "DLSSG.OrthoProjection", "DLSSG.MvecDilated", "DLSSG.MenuDetectionEnabled",
    "DLSSG.MVecsSubrectBaseX", "DLSSG.MVecsSubrectBaseY", "DLSSG.MVecsSubrectWidth", "DLSSG.MVecsSubrectHeight",
    "DLSSG.DepthSubrectBaseX", "DLSSG.DepthSubrectBaseY", "DLSSG.DepthSubrectWidth", "DLSSG.DepthSubrectHeight",
    "DLSSG.HUDLessSubrectBaseX", "DLSSG.HUDLessSubrectBaseY", "DLSSG.HUDLessSubrectWidth", "DLSSG.HUDLessSubrectHeight",
    "DLSSG.UISubrectBaseX", "DLSSG.UISubrectBaseY", "DLSSG.UISubrectWidth", "DLSSG.UISubrectHeight",
    "DLSSG.UIAlphaSubrectBaseX", "DLSSG.UIAlphaSubrectBaseY", "DLSSG.UIAlphaSubrectWidth", "DLSSG.UIAlphaSubrectHeight",
    "DLSSG.BidirectionalDistortionFieldSubrectBaseX", "DLSSG.BidirectionalDistortionFieldSubrectBaseY",
    "DLSSG.BidirectionalDistortionFieldSubrectWidth", "DLSSG.BidirectionalDistortionFieldSubrectHeight",
    "DLSSG.BidirectionalDistortionFieldLowPrecision.IsLowPrecision",
    "DLSSG.InputBackbufferSubrectBaseX", "DLSSG.InputBackbufferSubrectBaseY", "DLSSG.InputBackbufferSubrectWidth",
    "DLSSG.InputBackbufferSubrectHeight",
    "DLSSG.OutputInterpolatedSubrectBaseX", "DLSSG.OutputInterpolatedSubrectBaseY",
    "DLSSG.OutputInterpolatedSubrectWidth", "DLSSG.OutputInterpolatedSubrectHeight",
    "DLSSG.OutputRealSubrectBaseX", "DLSSG.OutputRealSubrectBaseY", "DLSSG.OutputRealSubrectWidth",
    "DLSSG.OutputRealSubrectHeight"};
static const char *const k_fg_zero_f[] = {
    "DLSSG.JitterOffsetX", "DLSSG.JitterOffsetY", "DLSSG.CameraPinholeOffsetX", "DLSSG.CameraPinholeOffsetY",
    "DLSSG.BidirectionalDistortionFieldLowPrecision.Bias", "DLSSG.BidirectionalDistortionFieldLowPrecision.Scale"};
static const char *const k_fg_null[] = {"DLSSG.UI", "DLSSG.UIAlpha", "DLSSG.BidirectionalDistortionField",
                                        "DLSSG.OutputReal", "DLSSG.OutputDisableInterpolation"};

// One frame's frame generation, as the recorder thread runs it (dlssg_run). NGX reads the matrices through the
// pointers set at the evaluation: they live in the job.
typedef struct {
    VkCommandBuffer cb;
    NgxResourceVK color, hudless, depth, motion, out[3];
    NgxResourceVK ui_alpha;  // (has_ui_alpha: DLSSG.UIAlpha)
    VkImage motion_image;  // (SAVAGEWIND_DLSSG_MV_TEST: cleared first)
    int count;
    bool make, reset, camera_motion, has_ui_alpha, recomp, dynamic;
    uint32_t w, h, rw, rh;
    VkFormat format;
    float clip_to_prev[4][4], prev_to_clip[4][4], view_to_clip[4][4], clip_to_view[4][4], to_lens[4][4];
    float msx, msy, cam_pos[3], cam_up[3], cam_right[3], cam_fwd[3], near_, far_, fovy, aspect;
} DlssgJob;

static void barrier_raw(VkCommandBuffer cb) {  // (vk_full_barrier would queue it: the recorder records itself here)
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

// The recorder thread (or the queue thread, with the recorder off): the feature made when the queue thread let the
// last one go, and the frame's evaluations
static void dlssg_run(void *arg) {
    DlssgJob *j = arg;
    if (atomic_load(&g_fg_failed) == 2) return;
    if (j->make || !g_fg) {
        if (!g_fg_params && !ok(N.alloc_params(&g_fg_params), "frame generation: parameters")) {
            atomic_store(&g_fg_failed, 2);
            return;
        }
        NgxParam *p = g_fg_params;
        p_setu(p, "CreationNodeMask", 1);
        p_setu(p, "VisibilityNodeMask", 1);
        p_setu(p, "Width", j->w);
        p_setu(p, "Height", j->h);
        p_setu(p, "DLSSG.BackbufferFormat", (unsigned)j->format);
        p_setu(p, "DLSSG.Width", j->w);  // (the generic width / height alone are deprecated for it)
        p_setu(p, "DLSSG.Height", j->h);
        // (read when the feature is made, not at the evaluations: NVIDIA's nvsdk_ngx_defs_dlssg.h)
        p_setu(p, "DLSSG.UserInterfaceRecompositionEnabled", j->recomp);
        // (the depth and motion images may change size from one evaluation to the next)
        p_setu(p, "DLSSG.DynamicResolution", j->dynamic);
        NgxResult r = N.create(j->cb, NGX_FEATURE_FRAMEGENERATION, p, &g_fg);
        LOG("[dlss] frame generation %ux%u (depth and motion %ux%u%s), format %d%s: %s\n", j->w, j->h, j->rw, j->rh,
            j->dynamic ? ", changing" : "", j->format, j->recomp ? ", HUD recomposition" : "", result_name(r));
        if (!NGX_OK(r)) {
            g_fg = NULL;
            atomic_store(&g_fg_failed, 2);  // (FSR 3 from then on: vk_dlssg_dispatch, device.c fg_wanted)
            return;
        }
        static bool made_once;  // (the first: NGX's frame generation library may have loaded just now)
        if (!made_once) made_once = true, dlss_exit_first();
    }
    if (j->motion_image) {
        VkClearColorValue zero;
        memset(&zero, 0, sizeof zero);
        VkImageSubresourceRange cr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(j->cb, j->motion_image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &cr);
        barrier_raw(j->cb);
    }
    NgxParam *p = g_fg_params;
    p_setp(p, "DLSSG.Backbuffer", &j->color);
    p_setp(p, "DLSSG.MVecs", &j->motion);
    p_setp(p, "DLSSG.Depth", &j->depth);
    p_setp(p, "DLSSG.HUDLess", &j->hudless);
    for (size_t i = 0; i < sizeof k_fg_null / sizeof *k_fg_null; i++) p_setp(p, k_fg_null[i], NULL);
    if (j->has_ui_alpha) p_setp(p, "DLSSG.UIAlpha", &j->ui_alpha);  // (set to NULL just above when there is none)
    for (size_t i = 0; i < sizeof k_fg_zero_u / sizeof *k_fg_zero_u; i++) p_setu(p, k_fg_zero_u[i], 0);
    p_setu(p, "DLSSG.ColorBuffersHDR", j->format == VK_FORMAT_A2B10G10R10_UNORM_PACK32);  // (HDR: PQ, exec.c vk_fg_generate)
    for (size_t i = 0; i < sizeof k_fg_zero_f / sizeof *k_fg_zero_f; i++) p_setf(p, k_fg_zero_f[i], 0);
    // The least linear depth (1 / (1 - depth)) between two surfaces: 40 is NGX's default, right for most games by
    // NVIDIA's guide. (testing) SAVAGEWIND_DLSSG_OBJSEP=<n>: another, 0 or more
    static float objsep = -1;
    if (objsep < 0) {
        objsep = 40;
        if (getenv("SAVAGEWIND_DLSSG_OBJSEP")) {
            objsep = fmaxf((float)atof(getenv("SAVAGEWIND_DLSSG_OBJSEP")), 0);
            LOG("[dlss] frame generation: object separation %g\n", objsep);
        }
    }
    p_setf(p, "DLSSG.MinRelativeLinearDepthObjectSeparation", objsep);
    p_setp(p, "DLSSG.CameraViewToClip", j->view_to_clip);
    p_setp(p, "DLSSG.ClipToCameraView", j->clip_to_view);
    p_setp(p, "DLSSG.ClipToLensClip", j->to_lens);
    p_setp(p, "DLSSG.ClipToPrevClip", j->clip_to_prev);
    p_setp(p, "DLSSG.PrevClipToClip", j->prev_to_clip);
    p_setf(p, "DLSSG.MvecScaleX", j->msx);
    p_setf(p, "DLSSG.MvecScaleY", j->msy);
    p_setf(p, "DLSSG.CameraPosX", j->cam_pos[0]), p_setf(p, "DLSSG.CameraPosY", j->cam_pos[1]);
    p_setf(p, "DLSSG.CameraPosZ", j->cam_pos[2]);
    p_setf(p, "DLSSG.CameraUpX", j->cam_up[0]), p_setf(p, "DLSSG.CameraUpY", j->cam_up[1]);
    p_setf(p, "DLSSG.CameraUpZ", j->cam_up[2]);
    p_setf(p, "DLSSG.CameraRightX", j->cam_right[0]), p_setf(p, "DLSSG.CameraRightY", j->cam_right[1]);
    p_setf(p, "DLSSG.CameraRightZ", j->cam_right[2]);
    p_setf(p, "DLSSG.CameraFwdX", j->cam_fwd[0]), p_setf(p, "DLSSG.CameraFwdY", j->cam_fwd[1]);
    p_setf(p, "DLSSG.CameraFwdZ", j->cam_fwd[2]);
    p_setf(p, "DLSSG.CameraNear", j->near_), p_setf(p, "DLSSG.CameraFar", j->far_);
    p_setf(p, "DLSSG.CameraFOV", j->fovy), p_setf(p, "DLSSG.CameraAspectRatio", j->aspect);
    p_setu(p, "DLSSG.CameraMotionIncluded", j->camera_motion);
    p_setu(p, "DLSSG.Reset", j->reset);
    p_setf(p, "DLSSG.MvecInvalidValue", 3.0e38f);  // (none are)
    p_setu(p, "DLSSG.MultiFrameCount", (unsigned)j->count);
    for (int k = 0; k < j->count; k++) {
        p_setp(p, "DLSSG.OutputInterpolated", &j->out[k]);
        p_setu(p, "DLSSG.MultiFrameIndex", (unsigned)k + 1);
        if (k) barrier_raw(j->cb);
        NgxResult r = N.evaluate(j->cb, g_fg, p, NULL);
        if (!NGX_OK(r)) {
            static int n;
            if (n++ < 8) LOG("[dlss] frame generation: evaluate %d of %d: %s (%#x)\n", k + 1, j->count, result_name(r), r);
            atomic_store(&g_fg_failed, 1);
            return;
        }
    }
}

// Whether a job failed is known here a frame late (as FSR 3's, exec.c fg_run): that frame's generated frames are
// undefined, and the next call answers false (the history starts over).
bool vk_dlssg_dispatch(VkCommandBuffer cb, const DlssgFrame *f) {
    int failed = atomic_load(&g_fg_failed);
    if (failed == 2 && g_fg_available) {
        g_fg_available = false;  // (FSR 3 from then on: device.c fg_wanted)
        LOG("[dlss] NGX can't make frame generation here: AMD FSR 3 instead\n");
    }
    if (!g_fg_available || !cb) return false;
    if (failed == 1) {
        atomic_store(&g_fg_failed, 0);
        return false;
    }
    uint32_t w = f->color->width, h = f->color->height, rw = f->depth->width, rh = f->depth->height;
    // The HUD interpolated apart from the scene and put back over it (SAVAGEWIND_DLSSG_UI_RECOMP=1; with DLSSG.UIAlpha)
    static int recomp_on = -1;
    if (recomp_on < 0) recomp_on = getenv("SAVAGEWIND_DLSSG_UI_RECOMP") != NULL;
    bool recomp = recomp_on && f->ui_alpha;
    bool make = false;
    // (Dynamic resolution: the scene's size is each evaluation's; making it again at every step waited for the GPU.
    // Out of Dynamic the size follows a frame later: made again then, once)
    bool dynamic = dynamic_res_active();
    if (dynamic && g_fg_dynamic) g_fg_rw = rw, g_fg_rh = rh;
    if (g_fg_w != w || g_fg_h != h || g_fg_rw != rw || g_fg_rh != rh || g_fg_format != f->view_format ||
        g_fg_recomp != recomp || (dynamic && !g_fg_dynamic)) {
        if (g_fg_w) vk_wait_idle_for_contexts();  // (frames in flight still use it; the recorder drained)
        vk_dlssg_release();
        g_fg_w = w, g_fg_h = h, g_fg_rw = rw, g_fg_rh = rh, g_fg_format = f->view_format, g_fg_recomp = recomp;
        g_fg_dynamic = dynamic;
        make = true;
    }

    // exec.c's clip space is OpenGL's (y up, z -1..1), its depth image's rows go ysign's way and its depth values are
    // (z / w + 1) / 2 (gl_depth) or z / w. NGX's (D3D's): uv.y = (1 - y) / 2 and depth = z / w. s takes the first
    // to the second, so that a depth sample and its pixel give NGX the point exec.c's matrices put there.
    const double g = f->gl_depth ? 0.5 : 1;
    const double s[16] = {1, 0, 0, 0, 0, -f->ysign, 0, 0, 0, 0, g, f->gl_depth ? 0.5 : 0, 0, 0, 0, 1};
    double si[16], vpi[16], pvpi[16], pi[16], t[16], t2[16];
    if (!inv4(s, si) || !inv4(f->vp, vpi) || !inv4(f->prev_vp, pvpi) || !inv4(f->proj, pi)) return false;
    static DlssgJob jobs[8];  // (the recorder is never 8 frames behind: a submission a frame waits for it)
    static unsigned nj;
    DlssgJob *j = &jobs[nj++ & 7];
    memset(j, 0, sizeof *j);
    j->cb = cb, j->make = make, j->w = w, j->h = h, j->rw = rw, j->rh = rh, j->format = f->view_format;
    j->recomp = recomp, j->dynamic = dynamic;
    mul4(s, f->prev_vp, t), mul4(t, vpi, t2), mul4(t2, si, t), to_ngx(t, j->clip_to_prev);
    mul4(s, f->vp, t), mul4(t, pvpi, t2), mul4(t2, si, t), to_ngx(t, j->prev_to_clip);
    mul4(s, f->proj, t), to_ngx(t, j->view_to_clip);
    mul4(pi, si, t), to_ngx(t, j->clip_to_view);
    static const double id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    to_ngx(id, j->to_lens);
    // (exec.c's motion vectors: uv in the previous frame minus uv in this one; NGX takes pixels of their image)
    static float msx = 0, msy = 0;  // (testing) SAVAGEWIND_DLSSG_MVSIGN=<x>,<y>: the vectors' signs
    if (!msx) {
        msx = msy = 1;
        if (getenv("SAVAGEWIND_DLSSG_MVSIGN")) sscanf(getenv("SAVAGEWIND_DLSSG_MVSIGN"), "%f,%f", &msx, &msy);
    }
    j->msx = (float)rw * msx, j->msy = (float)rh * msy;
    j->camera_motion = true;
    static int mtx_test = -1;  // (testing the matrices) SAVAGEWIND_DLSSG_MV_TEST=1: no motion vectors, camera motion
    if (mtx_test < 0) mtx_test = getenv("SAVAGEWIND_DLSSG_MV_TEST") != NULL;  // from depth and clipToPrevClip alone
    if (mtx_test) j->motion_image = f->motion->image, j->camera_motion = false;
    // Multi frame generation: one evaluation per frame, multiFrameIndex 1 .. count (the later ones reuse the first's
    // work, NVIDIA's guide). A change of count starts over.
    static int last_count;
    j->reset = f->reset || f->count != last_count;
    last_count = f->count;
    j->count = f->count;
    j->color = image_resource(f->color, f->view_format, false);
    j->hudless = image_resource(f->hudless, f->view_format, false);
    j->has_ui_alpha = f->ui_alpha != NULL;
    if (j->has_ui_alpha) j->ui_alpha = image_resource(f->ui_alpha, f->ui_alpha->format, false);
    j->depth = image_resource(f->depth, f->depth->format, false);
    j->motion = image_resource(f->motion, f->motion->format, false);
    for (int k = 0; k < f->count; k++) j->out[k] = image_resource(f->out[k], f->out[k]->format, true);
    memcpy(j->cam_pos, f->cam_pos, sizeof j->cam_pos), memcpy(j->cam_up, f->cam_up, sizeof j->cam_up);
    memcpy(j->cam_right, f->cam_right, sizeof j->cam_right), memcpy(j->cam_fwd, f->cam_fwd, sizeof j->cam_fwd);
    j->near_ = f->near_, j->far_ = f->far_, j->fovy = f->fovy, j->aspect = (float)rw / rh;
    if (rec_on()) rec_custom(dlssg_run, j);
    else dlssg_run(j);
    return true;
}

#else

void vk_dlss_required_instance_extensions(const char ***names, unsigned *count) {
    if (names) *names = NULL;
    if (count) *count = 0;
}
void vk_dlss_required_device_extensions(const char ***names, unsigned *count) {
    if (names) *names = NULL;
    if (count) *count = 0;
}
bool vk_dlss_init(void) { return false; }
void vk_dlss_shutdown(void) {}
bool vk_dlss_available(void) { return false; }
bool vk_dlss_apply(VkCommandBuffer cb, TexBackend *color, TexBackend *depth, TexBackend *motion, TexBackend *bias,
                   TexBackend *output, unsigned quality, float jitter_x, float jitter_y, float mv_scale_x,
                   float mv_scale_y, bool reset) {
    (void)cb, (void)color, (void)depth, (void)motion, (void)bias, (void)output, (void)quality, (void)jitter_x, (void)jitter_y;
    (void)mv_scale_x, (void)mv_scale_y, (void)reset;
    return false;
}
bool vk_dlssg_available(void) { return false; }
int vk_dlssg_max_mult(void) { return 2; }
bool vk_dlssg_live(void) { return false; }
void vk_dlssg_release(void) {}
bool vk_dlssg_dispatch(VkCommandBuffer cb, const DlssgFrame *f) {
    (void)cb, (void)f;
    return false;
}

#endif
