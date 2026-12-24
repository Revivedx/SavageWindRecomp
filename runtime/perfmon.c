// Performance overlay numbers (runtime/perfmon.h). Frame times come from the game's presents; the machine's numbers
// are sampled twice a second on a thread of their own (some of the calls take milliseconds), only once the overlay
// asks for them. Libraries that only some machines have are loaded at run time: NVML (NVIDIA's driver library, for
// the GPU), on Windows PDH (the system's performance counters: pdh_lib) and AMD's display library (ADL, for an AMD
// GPU). A missing one leaves its numbers at -1.
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "perfmon.h"
#include "framepace.h"
#include "game_sites.h"
#include "kernel.h"
#include "platform.h"
#include "rt.h"

#ifdef _WIN32
#include <windows.h>
#define PSAPI_VERSION 2
#include <psapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#else
#include <dirent.h>
#include <dlfcn.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#endif
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static float g_cost_clock_ms;  // (the sampler thread) the slowest read of the processor's clock since the last sample
static PerfStats g_stats;
static char g_gpu_hint[96];
static uint64_t g_vram_total_mb;  // Vulkan heap fallback, protected by g_lock
#ifdef __linux__
static int g_gpu_drm_major = -1, g_gpu_drm_minor = -1;  // protected by g_lock, like the name
#endif

static void gpu_hint(char out[96]) {
    pthread_mutex_lock(&g_lock);
    memcpy(out, g_gpu_hint, sizeof g_gpu_hint);
    pthread_mutex_unlock(&g_lock);
}

// PlayerInfo's copy can outlive Link during scene changes. Read it only while playing, on the presenting thread,
// rather than the machine sampler; the heap stays mapped until presents stop for reboot (main.c teardown).
bool perfmon_position(float out[3]) {
    extern volatile int g_movie_playing;  // runtime/hle/movie.c
    if (g_rt_unwind || !g_site.player_info || !g_site.screen_mgr || !g_site.event_mgr || g_movie_playing > 0)
        return false;
    if (framepace_title_ui() || framepace_loading_ui() || framepace_in_event()) return false;
    uint64_t pinfo = *(uint64_t *)(uintptr_t)g_site.player_info;
    uint64_t size = kernel_heap_size();
    if (size < 0x94 || (pinfo & 7) || pinfo < HEAP_BASE || pinfo - HEAP_BASE > size - 0x94) return false;
    float pos[3];
    // Same game-maintained copy as the clock probe (hle/framepace.c), not the actor's writable position.
#define VF(T, base, off) (*(T *)(uintptr_t)((base) + (off)))
    for (int i = 0; i < 3; i++) {
        pos[i] = VF(float, pinfo, 0x88 + 4 * i);
        if (!isfinite(pos[i])) return false;
    }
#undef VF
    memcpy(out, pos, sizeof pos);
    return true;
}

// ------------------------------------------------------------------ frames
// A second of presents at the 360 fps ceiling needs more samples than the 120 points in the graph.
enum { FRAME_WINDOW = 512 };
static uint64_t g_last_frame_ns;
static float g_ring[FRAME_WINDOW];
static uint64_t g_ring_at[FRAME_WINDOW];  // when each frame ended
static int g_ring_n, g_ring_pos;

void perfmon_frame(void) {
    uint64_t now = plat_now_ns();
    pthread_mutex_lock(&g_lock);
    if (g_last_frame_ns) {
        g_ring[g_ring_pos] = (float)((now - g_last_frame_ns) / 1e6);
        g_ring_at[g_ring_pos] = now;
        g_ring_pos = (g_ring_pos + 1) % FRAME_WINDOW;
        if (g_ring_n < FRAME_WINDOW) g_ring_n++;
    }
    g_last_frame_ns = now;
    pthread_mutex_unlock(&g_lock);
}

static uint64_t g_gen_at[512];  // when each generated frame was presented (the last 512)
static unsigned g_gen_n;

void perfmon_generated_frame(void) {
    uint64_t now = plat_now_ns();
    pthread_mutex_lock(&g_lock);
    g_gen_at[g_gen_n++ % 512] = now;
    pthread_mutex_unlock(&g_lock);
}

static void frames_summary(PerfStats *s) {  // (lock held)
    uint64_t now = plat_now_ns();
    int gen = 0;
    for (unsigned i = 0; i < 512 && i < g_gen_n && now - g_gen_at[(g_gen_n - 1 - i) % 512] <= 1000000000ull; i++) gen++;
    s->fps_generated = (float)gen;
    double sum = 0, mx = 0;
    int n = 0;
    for (int i = 0; i < g_ring_n; i++) {
        int k = (g_ring_pos - 1 - i + FRAME_WINDOW) % FRAME_WINDOW;
        if (now - g_ring_at[k] > 1000000000ull) break;  // the last second
        sum += g_ring[k];
        if (g_ring[k] > mx) mx = g_ring[k];
        n++;
    }
    s->fps = n && sum > 0 ? (float)(n * 1000.0 / sum) : 0;
    s->frame_ms_avg = n ? (float)(sum / n) : 0;
    s->frame_ms_max = (float)mx;
    for (int i = 0; i < PERF_HISTORY; i++) {  // oldest first; frames not seen yet read 0
        int age = PERF_HISTORY - 1 - i;
        s->frame_ms[i] = age < g_ring_n ? g_ring[(g_ring_pos - 1 - age + FRAME_WINDOW) % FRAME_WINDOW] : 0;
    }
}

// ------------------------------------------------------------------ CPU name
static void cpu_name(char *out, size_t cap) {
    out[0] = 0;
#if defined(__x86_64__) || defined(__i386__)
    unsigned r[12];
    if (__get_cpuid_max(0x80000000, NULL) >= 0x80000004) {
        for (unsigned i = 0; i < 3; i++) __get_cpuid(0x80000002 + i, &r[i * 4], &r[i * 4 + 1], &r[i * 4 + 2], &r[i * 4 + 3]);
        char b[49];
        memcpy(b, r, 48);
        b[48] = 0;
        char *p = b;
        while (*p == ' ') p++;
        snprintf(out, cap, "%s", p);
        for (char *e = out + strlen(out); e > out && e[-1] == ' '; e--) e[-1] = 0;
    }
#elif defined(__APPLE__)
    size_t len = cap;  // ("Apple M4")
    if (sysctlbyname("machdep.cpu.brand_string", out, &len, NULL, 0) || !out[0]) snprintf(out, cap, "CPU");
#else
    snprintf(out, cap, "CPU");
#endif
}

// ------------------------------------------------------------------ NVML (NVIDIA)
typedef struct { unsigned gpu, memory; } NvmlUtil;
typedef struct { unsigned long long total, free, used; } NvmlMem;
static struct {
    bool tried, ok;
    void *dev;
    int (*init)(void);
    int (*count)(unsigned *);
    int (*handle)(unsigned, void **);
    int (*name)(void *, char *, unsigned);
    int (*util)(void *, NvmlUtil *);
    int (*temp)(void *, int, unsigned *);
    int (*mem)(void *, NvmlMem *);
    int (*power)(void *, unsigned *);
    int (*clock)(void *, int, unsigned *);
} nv;

static void *lib_open(const char *name) {
#ifdef _WIN32
    return (void *)LoadLibraryA(name);
#else
    return dlopen(name, RTLD_NOW | RTLD_LOCAL);
#endif
}
static void *lib_sym(void *lib, const char *name) {
#ifdef _WIN32
    return (void *)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

static void nvml_open(PerfStats *s) {
    char hint[96];
    gpu_hint(hint);
    if (!hint[0]) return;  // the launcher can start sampling before Vulkan has selected a device
    nv.tried = true;
#ifdef _WIN32
    void *lib = lib_open("nvml.dll");
    if (!lib) lib = lib_open("C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
#else
    void *lib = lib_open("libnvidia-ml.so.1");
#endif
    if (!lib) return;
    nv.init = lib_sym(lib, "nvmlInit_v2");
    nv.count = lib_sym(lib, "nvmlDeviceGetCount_v2");
    nv.handle = lib_sym(lib, "nvmlDeviceGetHandleByIndex_v2");
    nv.name = lib_sym(lib, "nvmlDeviceGetName");
    nv.util = lib_sym(lib, "nvmlDeviceGetUtilizationRates");
    nv.temp = lib_sym(lib, "nvmlDeviceGetTemperature");
    nv.mem = lib_sym(lib, "nvmlDeviceGetMemoryInfo");
    nv.power = lib_sym(lib, "nvmlDeviceGetPowerUsage");
    nv.clock = lib_sym(lib, "nvmlDeviceGetClockInfo");
    if (!nv.init || !nv.count || !nv.handle || nv.init() != 0) return;
    unsigned n = 0;
    if (nv.count(&n) != 0 || !n) return;
    for (unsigned i = 0; i < n; i++) {  // never substitute a different GPU for the rendering device
        void *d = NULL;
        char nm[96] = "";
        if (nv.handle(i, &d) != 0) continue;
        if (nv.name) nv.name(d, nm, sizeof nm);
        if (nm[0] && strstr(hint, nm)) {
            nv.dev = d;
            snprintf(s->gpu_name, sizeof s->gpu_name, "%s", nm);
            break;
        }
    }
    nv.ok = nv.dev != NULL;
    LOG("[perf] NVML: %s\n", nv.ok ? s->gpu_name : "no device");
}

static void nvml_sample(PerfStats *s) {
    if (!nv.tried) nvml_open(s);
    if (!nv.ok) return;
    gpu_hint(s->gpu_name);
    NvmlUtil u;
    NvmlMem m;
    unsigned v;
    if (nv.util && nv.util(nv.dev, &u) == 0) s->gpu_pct = (float)u.gpu;
    if (nv.temp && nv.temp(nv.dev, 0 /* NVML_TEMPERATURE_GPU */, &v) == 0) s->gpu_temp_c = (float)v;
    if (nv.mem && nv.mem(nv.dev, &m) == 0) s->vram_used_mb = (float)(m.used >> 20), s->vram_total_mb = (float)(m.total >> 20);
    if (nv.power && nv.power(nv.dev, &v) == 0) s->gpu_power_w = v / 1000.0f;
    if (nv.clock && nv.clock(nv.dev, 0 /* NVML_CLOCK_GRAPHICS */, &v) == 0) s->gpu_clock_mhz = (float)v;
}

// ------------------------------------------------------------------ platform: CPU, memory, temperatures
#ifdef _WIN32

// What the OS itself measures, for anything that is not NVIDIA with NVML (above): the GPU Engine and
// GPU Adapter Memory counters cover every adapter — Intel, AMD, NVIDIA without the driver's NVML.
// gpu_pct sums the 3D engine instances (what Task Manager's 3D graph shows); the name is the Vulkan
// device's (perfmon_set_gpu_hint). Fill in what NVML left at -1 only.
#include <pdh.h>
#ifndef PDH_MORE_DATA  // mingw's pdh.h lacks it; PDH returns its own HRESULT, not ERROR_MORE_DATA
#define PDH_MORE_DATA ((PDH_STATUS)0x800007D2)
#endif
// Every PDH function, taken at run time from Windows' own pdh.dll in System32 (by its whole path: by name, another one
// loaded already would do). Linked to, a pdh.dll beside savagewind.exe came first, and one that lacked a function kept
// the program from starting at all (#1846). Only the sampling thread is here.
static struct {
    bool tried, ok;  // (ok: a query can be made and read; array and value may still be missing)
    PDH_STATUS (WINAPI *open)(LPCSTR, DWORD_PTR, PDH_HQUERY *);
    PDH_STATUS (WINAPI *add)(PDH_HQUERY, LPCSTR, DWORD_PTR, PDH_HCOUNTER *);
    PDH_STATUS (WINAPI *collect)(PDH_HQUERY);
    PDH_STATUS (WINAPI *array)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PDH_FMT_COUNTERVALUE_ITEM_A *);
    PDH_STATUS (WINAPI *value)(PDH_HCOUNTER, DWORD, LPDWORD, PDH_FMT_COUNTERVALUE *);
} pdh;

static void pdh_bind(void *lib) {
    pdh.tried = true;
    pdh.open = lib_sym(lib, "PdhOpenQueryA");
    pdh.add = lib_sym(lib, "PdhAddEnglishCounterA");
    pdh.collect = lib_sym(lib, "PdhCollectQueryData");
    pdh.array = lib_sym(lib, "PdhGetFormattedCounterArrayA");
    pdh.value = lib_sym(lib, "PdhGetFormattedCounterValue");
    pdh.ok = pdh.open && pdh.add && pdh.collect;
    if (!pdh.ok || !pdh.array || !pdh.value)
        LOG("[perf] pdh.dll lacks%s%s%s%s%s: some performance numbers are not shown\n", pdh.open ? "" : " PdhOpenQueryA",
            pdh.add ? "" : " PdhAddEnglishCounterA", pdh.collect ? "" : " PdhCollectQueryData",
            pdh.array ? "" : " PdhGetFormattedCounterArrayA", pdh.value ? "" : " PdhGetFormattedCounterValue");
}

static bool pdh_lib(void) {
    if (pdh.tried) return pdh.ok;
    pdh.tried = true;
    wchar_t path[MAX_PATH + 16];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    HMODULE lib = NULL;
    if (n && n < MAX_PATH) {
        wcscpy(path + n, L"\\pdh.dll");
        lib = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (lib) pdh_bind((void *)lib);
    else LOG("[perf] Windows' pdh.dll can't be loaded (error %lu): some performance numbers are not shown\n", GetLastError());
    return pdh.ok;
}

static struct { PDH_HQUERY q; PDH_HCOUNTER eng, mem, shared; bool tried, ok, mem_ok, shared_ok; } wp;
typedef struct { LUID luid; bool valid, shared; } PdhGpu;
static PdhGpu g_pdh_gpu;  // protected by g_lock; the launcher can start sampling before device selection

void perfmon_set_gpu_luid(const uint8_t *luid, bool shared) {
    pthread_mutex_lock(&g_lock);
    g_pdh_gpu = (PdhGpu){.valid = luid != NULL, .shared = shared};
    if (luid) memcpy(&g_pdh_gpu.luid, luid, sizeof g_pdh_gpu.luid);
    pthread_mutex_unlock(&g_lock);
}

static bool pdh_instance_luid(const char *name, LUID *luid) {
    const char *p = name ? strstr(name, "luid_0x") : NULL;
    if (!p || (p != name && p[-1] != '_') || strlen(p) < 33 ||
        strncmp(p + 15, "_0x", 3) || strncmp(p + 26, "_phys_", 6) || p[32] < '0' || p[32] > '9') return false;
    uint32_t parts[2] = {0};
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 8; j++) {
            char c = p[7 + 11 * i + j];
            unsigned digit;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            else return false;
            parts[i] = (parts[i] << 4) | digit;
        }
    // PDH prints high then low; the Windows LUID (and Vulkan's bytes) stores low then high.
    luid->HighPart = (LONG)parts[0];
    luid->LowPart = parts[1];
    return true;
}

static double pdh_sum(const PDH_FMT_COUNTERVALUE_ITEM_A *items, DWORD n, bool engines, const PdhGpu *gpu) {
    double all = 0, selected = 0;
    bool valid = false, matched = false;
    for (DWORD i = 0; i < n; i++) {
        const PDH_FMT_COUNTERVALUE *v = &items[i].FmtValue;
        if (v->CStatus != PDH_CSTATUS_VALID_DATA && v->CStatus != PDH_CSTATUS_NEW_DATA) continue;
        LUID luid;
        bool match = gpu->valid && pdh_instance_luid(items[i].szName, &luid) &&
                     luid.HighPart == gpu->luid.HighPart && luid.LowPart == gpu->luid.LowPart;
        valid = true;
        matched |= match;
        if (engines && (!items[i].szName || !strstr(items[i].szName, "engtype_3D"))) continue;
        double value = engines ? v->doubleValue : (double)v->largeValue;
        all += value;
        if (match) selected += value;
    }
    return valid ? (matched ? selected : all) : -1;
}

static double pdh_memory(PDH_HCOUNTER counter, const PdhGpu *gpu) {
    DWORD need = 0, n = 0;
    if (pdh.array(counter, PDH_FMT_LARGE, &need, &n, NULL) != (PDH_STATUS)PDH_MORE_DATA) return -1;
    PDH_FMT_COUNTERVALUE_ITEM_A *items = malloc(need);
    double bytes = -1;
    if (items && pdh.array(counter, PDH_FMT_LARGE, &need, &n, items) == ERROR_SUCCESS)
        bytes = pdh_sum(items, n, false, gpu);
    free(items);
    return bytes;
}

static void pdh_open(void) {
    wp.tried = true;
    if (!pdh_lib() || !pdh.array || pdh.open(NULL, 0, &wp.q) != ERROR_SUCCESS) return;
    if (pdh.add(wp.q, "\\GPU Engine(*)\\Utilization Percentage", 0, &wp.eng) != ERROR_SUCCESS) return;
    wp.mem_ok = pdh.add(wp.q, "\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &wp.mem) == ERROR_SUCCESS;
    wp.shared_ok = pdh.add(wp.q, "\\GPU Adapter Memory(*)\\Shared Usage", 0, &wp.shared) == ERROR_SUCCESS;
    pdh.collect(wp.q);  // prime: the utilization fractions read from the next sample on
    wp.ok = true;
    LOG("[perf] PDH GPU engine counters (any vendor)\n");
}

// AMD on Windows: AMD's Vulkan driver submits past what the GPU Engine counters above see (they read about 0% at full
// load), and NVML is NVIDIA's only, so an AMD GPU had no load, clock, temperature or power. They come from AMD's own
// display library (atiadlxx.dll, installed with the driver), when it's there: its PM log, the same sensors AMD's own
// overlay reads. Without it an AMD GPU's load shows as unknown, not as 0%.
#define ADL_SENSOR_MAX 256
#define ADL_GFXCLK 1
#define ADL_TEMP_EDGE 8
#define ADL_ACTIVITY_GFX 19
#define ADL_ASIC_POWER 23
#define ADL_BOARD_POWER 73  // (RDNA 4 reports this one and not ASIC power: an RX 9070 XT, 2026-11-07)
typedef struct { int supported, value; } AdlSensor;
typedef struct { int size; AdlSensor sensor[ADL_SENSOR_MAX]; char reserved[4096]; } AdlPmLog;
typedef struct {  // (ADL's AdapterInfo)
    int size, index;
    char udid[256];
    int bus, device, function, vendor;
    char name[256], display[256];
    int present, exist;
    char driver[256], driver_ext[256], pnp[256];
    int os_display;
} AdlAdapter;
static struct {
    bool tried, ok;
    void *ctx;
    int adapter;
    int (*pmlog)(void *, int, AdlPmLog *);
} adl;
static void *__stdcall adl_alloc(int n) { return malloc((size_t)n); }

static void adl_open(void) {
    adl.tried = true;
    void *lib = lib_open("atiadlxx.dll");
    if (!lib) return;
    int (*create)(void *(__stdcall *)(int), int, void **) = lib_sym(lib, "ADL2_Main_Control_Create");
    int (*count)(void *, int *) = lib_sym(lib, "ADL2_Adapter_NumberOfAdapters_Get");
    int (*info)(void *, AdlAdapter *, int) = lib_sym(lib, "ADL2_Adapter_AdapterInfo_Get");
    adl.pmlog = lib_sym(lib, "ADL2_New_QueryPMLogData_Get");
    int n = 0;
    if (!create || !count || !info || !adl.pmlog || create(adl_alloc, 1, &adl.ctx) != 0 || count(adl.ctx, &n) != 0 ||
        n <= 0 || n > 256) {
        LOG("[perf] AMD display library: can't be used\n");
        return;
    }
    AdlAdapter *a = calloc((size_t)n, sizeof *a);
    if (a && info(adl.ctx, a, n * (int)sizeof *a) == 0)
        for (int i = 0; i < n && !adl.ok; i++)  // (the one Vulkan renders on: a CPU's own graphics has a name too)
            if (a[i].present && a[i].vendor == 1002 &&
                (!g_gpu_hint[0] || strstr(g_gpu_hint, a[i].name) || strstr(a[i].name, g_gpu_hint))) {
                adl.adapter = a[i].index;
                adl.ok = true;
                LOG("[perf] AMD display library: %s (adapter %d)\n", a[i].name, a[i].index);
            }
    free(a);
    if (!adl.ok) LOG("[perf] AMD display library: no adapter named \"%s\"\n", g_gpu_hint);
}

static void adl_sample(PerfStats *s) {
    if (!strstr(g_gpu_hint, "AMD") && !strstr(g_gpu_hint, "Radeon")) return;
    s->gpu_pct = -1;  // (see above: PDH's reading is not the GPU's load here)
    if (!adl.tried) adl_open();
    if (!adl.ok) return;
    static AdlPmLog log;
    memset(&log, 0, sizeof log);
    if (adl.pmlog(adl.ctx, adl.adapter, &log) != 0) return;
    const AdlSensor *v = log.sensor;
    if (v[ADL_ACTIVITY_GFX].supported) s->gpu_pct = (float)v[ADL_ACTIVITY_GFX].value;
    if (v[ADL_GFXCLK].supported) s->gpu_clock_mhz = (float)v[ADL_GFXCLK].value;
    if (v[ADL_TEMP_EDGE].supported) s->gpu_temp_c = (float)v[ADL_TEMP_EDGE].value;
    if (v[ADL_ASIC_POWER].supported) s->gpu_power_w = (float)v[ADL_ASIC_POWER].value;
    else if (v[ADL_BOARD_POWER].supported) s->gpu_power_w = (float)v[ADL_BOARD_POWER].value;
    static int shown;
    if (shown++ < 12 && shown % 4 == 0)
        LOG("[perf] AMD sensors: load %d, clock %d, temperature %d, power %.0f W\n", v[ADL_ACTIVITY_GFX].value,
            v[ADL_GFXCLK].value, v[ADL_TEMP_EDGE].value, s->gpu_power_w);
}

static void pdh_sample(PerfStats *s) {
    if (!wp.tried) pdh_open();
    if (!wp.ok || nv.ok) return;  // NVML above is the richer source when it is there
    pthread_mutex_lock(&g_lock);
    PdhGpu gpu = g_pdh_gpu;
    pthread_mutex_unlock(&g_lock);
    if (g_gpu_hint[0] && s->gpu_name[0] == 0) snprintf(s->gpu_name, sizeof s->gpu_name, "%s", g_gpu_hint);
    PDH_STATUS cst = pdh.collect(wp.q);
    static bool diag;
    if (!diag && cst != ERROR_SUCCESS) { diag = true; LOG("[perf] PDH collect failed: %lx\n", (unsigned long)cst); }
    if (cst != ERROR_SUCCESS) return;
    DWORD need = 0, n = 0;
    PDH_STATUS ast = pdh.array(wp.eng, PDH_FMT_DOUBLE, &need, &n, NULL);
    if (ast != (PDH_STATUS)PDH_MORE_DATA) {
        if (!diag) { diag = true; LOG("[perf] PDH engine array probe: %lx\n", (unsigned long)ast); }
        return;
    }
    PDH_FMT_COUNTERVALUE_ITEM_A *items = malloc(need);
    bool got = items && pdh.array(wp.eng, PDH_FMT_DOUBLE, &need, &n, items) == ERROR_SUCCESS;
    if (!got) {
        if (!diag) { diag = true; LOG("[perf] PDH engine array failed: %lx\n", (unsigned long)ast); }
        free(items);
        return;
    }
    double sum = pdh_sum(items, n, true, &gpu);
    if (!diag) {  // one diagnostic line: how many engine instances, and what they look like
        diag = true;
        LOG("[perf] PDH %lu engine instances; e.g. \"%s\"; 3D sum %.1f\n", (unsigned long)n,
            n ? items[0].szName : "(none)", sum);
    }
    s->gpu_pct = (float)(sum > 100 ? 100 : sum);
    free(items);
    double bytes = wp.mem_ok ? pdh_memory(wp.mem, &gpu) : -1;
    if (gpu.shared && wp.shared_ok) {
        double shared = pdh_memory(wp.shared, &gpu);
        if (shared >= 0) bytes = (bytes >= 0 ? bytes : 0) + shared;
    }
    if (bytes >= 0) s->vram_used_mb = (float)((uint64_t)bytes >> 20);
}

static uint64_t ft64(FILETIME f) { return (uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime; }

static struct { bool tried, ok; PDH_HQUERY q; PDH_HCOUNTER c; } tz;

// The ACPI thermal zones (no driver needed). They are the firmware's, near the CPU on most boards; an exact CPU
// package temperature on Windows needs a kernel driver (what monitoring tools install), which Savage Wind doesn't.
static float thermal_zone_c(void) {
    if (!tz.tried) {
        tz.tried = true;
        tz.ok = pdh_lib() && pdh.array && pdh.open(NULL, 0, &tz.q) == ERROR_SUCCESS &&
                pdh.add(tz.q, "\\Thermal Zone Information(*)\\Temperature", 0, &tz.c) == ERROR_SUCCESS;
    }
    if (!tz.ok || pdh.collect(tz.q) != ERROR_SUCCESS) return -1;
    DWORD size = 0, count = 0;
    pdh.array(tz.c, PDH_FMT_DOUBLE, &size, &count, NULL);
    if (!size) return -1;
    PDH_FMT_COUNTERVALUE_ITEM_A *items = malloc(size);
    float best = -1;
    if (items && pdh.array(tz.c, PDH_FMT_DOUBLE, &size, &count, items) == ERROR_SUCCESS)
        for (DWORD i = 0; i < count; i++) {  // the hottest zone, in kelvin
            double c = items[i].FmtValue.doubleValue - 273.15;
            if (c > best && c < 150) best = (float)c;
        }
    free(items);
    return best;
}

// The cores' clock now, as Task Manager's "Speed": their rated frequency times "% Processor Performance" (over 100
// while they boost, under it while a power or heat limit holds them back). -1 when the counters aren't there.
static struct { bool tried, ok; PDH_HQUERY q; PDH_HCOUNTER freq, perf; } cc;
static float cpu_clock_mhz(void) {
    if (!cc.tried) {
        cc.tried = true;
        cc.ok = pdh_lib() && pdh.value && pdh.open(NULL, 0, &cc.q) == ERROR_SUCCESS &&
                pdh.add(cc.q, "\\Processor Information(_Total)\\Processor Frequency", 0, &cc.freq) == ERROR_SUCCESS &&
                pdh.add(cc.q, "\\Processor Information(_Total)\\% Processor Performance", 0, &cc.perf) == ERROR_SUCCESS;
        if (cc.ok) pdh.collect(cc.q);  // (prime: the performance is a rate, read from the next sample on)
    }
    PDH_FMT_COUNTERVALUE f, p;
    if (!cc.ok || pdh.collect(cc.q) != ERROR_SUCCESS ||
        pdh.value(cc.freq, PDH_FMT_DOUBLE, NULL, &f) != ERROR_SUCCESS ||
        pdh.value(cc.perf, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, NULL, &p) != ERROR_SUCCESS)
        return -1;
    double mhz = f.doubleValue * p.doubleValue / 100.0;
    return mhz > 0 ? (float)mhz : -1;
}

static void platform_sample(PerfStats *s, double dt) {
    static uint64_t p_idle, p_kern, p_user, p_proc;
    FILETIME idle, kern, user, cr, ex, pk, pu;
    if (GetSystemTimes(&idle, &kern, &user) && GetProcessTimes(GetCurrentProcess(), &cr, &ex, &pk, &pu)) {
        uint64_t i = ft64(idle), k = ft64(kern), u = ft64(user), p = ft64(pk) + ft64(pu);
        uint64_t total = (k - p_kern) + (u - p_user);  // (kernel time includes idle)
        if (p_kern && total) {
            s->cpu_total_pct = 100.0f * (float)(total - (i - p_idle)) / (float)total;
            s->cpu_game_pct = 100.0f * (float)(p - p_proc) / (float)total;
        }
        p_idle = i, p_kern = k, p_user = u, p_proc = p;
    }
    (void)dt;
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    if (GlobalMemoryStatusEx(&ms)) {
        s->ram_total_mb = (float)(ms.ullTotalPhys >> 20);
        s->ram_used_mb = (float)((ms.ullTotalPhys - ms.ullAvailPhys) >> 20);
    }
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) s->ram_game_mb = (float)(pmc.WorkingSetSize >> 20);
    s->cpu_temp_c = thermal_zone_c();
    s->cpu_temp_source = "ACPI thermal zone";
    // The clock is read once in 10 s, for the log's [perf] line alone (the average since the last read): not with every
    // sample. It is the one reading the build that #1803 found slower had added to this thread, the same night its
    // reporter's title screen went from a worst frame of 12-28 ms each second to 57-176 ms; reading the processors'
    // clock can stop every core for a moment. g_cost_clock_ms tells the log what it took.
    static int turn;
    if (turn++ % 20 == 0) {
        uint64_t t0 = plat_now_ns();
        s->cpu_clock_mhz = cpu_clock_mhz();
        float ms = (float)((double)(plat_now_ns() - t0) / 1e6);
        if (ms > g_cost_clock_ms) g_cost_clock_ms = ms;  // (the sampler thread's own; handed over under g_lock)
    }
}
#else
static float read_float_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    double v = -1;
    if (fscanf(f, "%lf", &v) != 1) v = -1;
    fclose(f);
    return (float)v;
}

// hwmon: k10temp (AMD Tctl) or coretemp (Intel package); else the x86_pkg_temp thermal zone
static float cpu_temp_linux(const char **src) {
    static char path[300];
    static const char *source;
    static bool found;
    if (!found) {
        found = true;
        DIR *d = opendir("/sys/class/hwmon");
        struct dirent *e;
        while (d && (e = readdir(d)) && !path[0]) {
            char np[300], nm[64] = "";
            snprintf(np, sizeof np, "/sys/class/hwmon/%s/name", e->d_name);
            FILE *f = fopen(np, "r");
            if (!f) continue;
            if (fscanf(f, "%63s", nm) != 1) nm[0] = 0;
            fclose(f);
            if (!strcmp(nm, "k10temp") || !strcmp(nm, "coretemp") || !strcmp(nm, "zenpower")) {
                snprintf(path, sizeof path, "/sys/class/hwmon/%s/temp1_input", e->d_name);
                source = !strcmp(nm, "coretemp") ? "coretemp" : nm[0] == 'k' ? "k10temp" : "zenpower";
            }
        }
        if (d) closedir(d);
    }
    *src = source;
    if (!path[0]) return -1;
    float v = read_float_file(path);
    return v < 0 ? -1 : v / 1000.0f;
}

// Arm Mali and other devfreq GPUs (RK3588's Mali-G610: /sys/class/devfreq/fb000000.gpu): "load" is "<percent>@<Hz>",
// cur_freq the clock; the temperature from the thermal zone whose type names the GPU. Unified memory: no VRAM.
static bool devfreq_gpu_sample(PerfStats *s) {
    static char dev[300], tz[300];
    static bool tried;
    if (!tried) {
        tried = true;
        DIR *d = opendir("/sys/class/devfreq");
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) && !dev[0])
                if (strstr(e->d_name, "gpu") || strstr(e->d_name, "mali")) snprintf(dev, sizeof dev, "/sys/class/devfreq/%s", e->d_name);
            closedir(d);
        }
        for (int i = 0; i < 32 && !tz[0]; i++) {
            char p[200], t[64] = {0};
            snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/type", i);
            FILE *f = fopen(p, "r");
            if (!f) continue;
            if (fgets(t, sizeof t, f) && strstr(t, "gpu")) snprintf(tz, sizeof tz, "/sys/class/thermal/thermal_zone%d/temp", i);
            fclose(f);
        }
    }
    if (!dev[0]) return false;
    char hint[96];
    gpu_hint(hint);
    snprintf(s->gpu_name, sizeof s->gpu_name, "%s", hint[0] ? hint : "GPU");
    char p[400];
    snprintf(p, sizeof p, "%s/load", dev);
    FILE *f = fopen(p, "r");
    if (f) {
        int load = -1;
        if (fscanf(f, "%d", &load) == 1 && load >= 0) s->gpu_pct = (float)load;
        fclose(f);
    }
    snprintf(p, sizeof p, "%s/cur_freq", dev);
    float hz = read_float_file(p);
    if (hz > 0) s->gpu_clock_mhz = hz / 1e6f;
    if (tz[0]) {
        float t = read_float_file(tz);
        if (t > 0) s->gpu_temp_c = t / 1000.0f;
    }
    return true;
}

// Match the Vulkan DRM node first; it can be renderD128 even when the card node is card1. Without an identity,
// only accept an unambiguous AMD device. Never attach another adapter's counters to the rendering GPU's name.
static bool amdgpu_find(char *dev, size_t cap, const char *sysfs, int major, int minor) {
    dev[0] = 0;
    char p[512];
    if (major >= 0 && minor >= 0) {
        snprintf(dev, cap, "%s/dev/char/%d:%d/device", sysfs, major, minor);
        snprintf(p, sizeof p, "%s/gpu_busy_percent", dev);
        if (access(p, R_OK) == 0) return true;
        dev[0] = 0;
        return false;
    }
    snprintf(p, sizeof p, "%s/class/drm", sysfs);
    DIR *d = opendir(p);
    if (!d) return false;
    struct dirent *e;
    unsigned matches = 0;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "card", 4) || !e->d_name[4] ||
            strspn(e->d_name + 4, "0123456789") != strlen(e->d_name + 4)) continue;
        snprintf(p, sizeof p, "%s/class/drm/%s/device/gpu_busy_percent", sysfs, e->d_name);
        if (access(p, R_OK) != 0) continue;
        snprintf(dev, cap, "%s/class/drm/%s/device", sysfs, e->d_name);
        matches++;
    }
    closedir(d);
    if (matches == 1) return true;
    dev[0] = 0;
    return false;
}

// AMD GPUs: amdgpu's sysfs (busy percent, VRAM, hwmon temperature); false: no matching amdgpu device.
static bool amdgpu_sample(PerfStats *s) {
    char dev[512], hint[96];
    int major = -1, minor = -1;
#ifdef __linux__
    pthread_mutex_lock(&g_lock);
    major = g_gpu_drm_major;
    minor = g_gpu_drm_minor;
    pthread_mutex_unlock(&g_lock);
#endif
    // Resolve each sample so selection made after the overlay starts also takes effect.
    if (!amdgpu_find(dev, sizeof dev, "/sys", major, minor)) return false;
    gpu_hint(hint);
    snprintf(s->gpu_name, sizeof s->gpu_name, "%s", hint[0] ? hint : "AMD GPU");
    char p[640];
    snprintf(p, sizeof p, "%s/gpu_busy_percent", dev); s->gpu_pct = read_float_file(p);
    snprintf(p, sizeof p, "%s/mem_info_vram_used", dev); float u = read_float_file(p);
    snprintf(p, sizeof p, "%s/mem_info_vram_total", dev); float t = read_float_file(p);
    if (u >= 0) s->vram_used_mb = u / 1048576.0f;
    if (t >= 0) s->vram_total_mb = t / 1048576.0f;
    DIR *d;
    snprintf(p, sizeof p, "%s/hwmon", dev);
    if ((d = opendir(p))) {
        struct dirent *e;
        while ((e = readdir(d)))
            if (e->d_name[0] != '.') {
                char q[1024];
                snprintf(q, sizeof q, "%s/%s/temp1_input", p, e->d_name);
                float v = read_float_file(q);
                if (v >= 0) s->gpu_temp_c = v / 1000.0f;
            }
        closedir(d);
    }
    return true;
}

#ifdef __APPLE__
// macOS: the machine's CPU ticks (Mach), this process's CPU time (getrusage), memory (hw.memsize, VM statistics, the
// process's physical footprint: Activity Monitor's "Memory") and the GPU's load and memory in use (IOAccelerator's
// PerformanceStatistics, readable without privileges). No temperatures: Apple Silicon has them only behind private
// interfaces.
static void mac_gpu_sample(PerfStats *s) {
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS) return;
    for (io_object_t o; (o = IOIteratorNext(it)); IOObjectRelease(o)) {
        CFMutableDictionaryRef props = NULL;
        if (IORegistryEntryCreateCFProperties(o, &props, kCFAllocatorDefault, 0) != KERN_SUCCESS || !props) continue;
        CFTypeRef ps = CFDictionaryGetValue(props, CFSTR("PerformanceStatistics"));
        if (ps && CFGetTypeID(ps) == CFDictionaryGetTypeID()) {
            int64_t v;
            CFTypeRef n = CFDictionaryGetValue((CFDictionaryRef)ps, CFSTR("Device Utilization %"));
            if (n && CFGetTypeID(n) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)n, kCFNumberSInt64Type, &v))
                s->gpu_pct = (float)v;
            n = CFDictionaryGetValue((CFDictionaryRef)ps, CFSTR("In use system memory"));
            if (n && CFGetTypeID(n) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)n, kCFNumberSInt64Type, &v))
                s->vram_used_mb = (float)(v >> 20);
        }
        CFRelease(props);
    }
    IOObjectRelease(it);
}

static void platform_sample(PerfStats *s, double dt) {
    (void)dt;
    static uint64_t p_idle, p_total, p_proc_us;
    // (once: each mach_host_self() adds a reference to the host port, never released - twice a sample, the port's
    // reference count would overflow after a few hours)
    static mach_port_t host = MACH_PORT_NULL;
    if (host == MACH_PORT_NULL) host = mach_host_self();
    host_cpu_load_info_data_t cl;
    mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(host, HOST_CPU_LOAD_INFO, (host_info_t)&cl, &n) == KERN_SUCCESS) {
        uint64_t idle = cl.cpu_ticks[CPU_STATE_IDLE], total = 0;
        for (int i = 0; i < CPU_STATE_MAX; i++) total += cl.cpu_ticks[i];
        struct rusage ru;
        getrusage(RUSAGE_SELF, &ru);
        uint64_t proc_us = (uint64_t)ru.ru_utime.tv_sec * 1000000 + ru.ru_utime.tv_usec +
                           (uint64_t)ru.ru_stime.tv_sec * 1000000 + ru.ru_stime.tv_usec;
        if (p_total && total > p_total) {
            s->cpu_total_pct = 100.0f * (float)((total - p_total) - (idle - p_idle)) / (float)(total - p_total);
            // (ticks are 1/100 s of one core, summed over all of them: the process's time over the same span)
            double span_us = (double)(total - p_total) * 1e6 / (double)sysconf(_SC_CLK_TCK);
            if (span_us > 0) s->cpu_game_pct = (float)(100.0 * (double)(proc_us - p_proc_us) / span_us);
        }
        p_idle = idle, p_total = total, p_proc_us = proc_us;
    }
    uint64_t mem = 0;
    size_t len = sizeof mem;
    if (!sysctlbyname("hw.memsize", &mem, &len, NULL, 0) && mem) {
        s->ram_total_mb = (float)(mem >> 20);
        vm_statistics64_data_t vm;
        mach_msg_type_number_t vn = HOST_VM_INFO64_COUNT;
        if (host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&vm, &vn) == KERN_SUCCESS) {
            uint64_t used = ((uint64_t)vm.active_count + vm.wire_count + vm.compressor_page_count) * (uint64_t)vm_kernel_page_size;
            s->ram_used_mb = (float)(used >> 20);
        }
    }
    task_vm_info_data_t ti;
    mach_msg_type_number_t tn = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&ti, &tn) == KERN_SUCCESS)
        s->ram_game_mb = (float)(ti.phys_footprint >> 20);
    gpu_hint(s->gpu_name);
    mac_gpu_sample(s);
}
#else
static void platform_sample(PerfStats *s, double dt) {
    static unsigned long long p_idle, p_total, p_proc;
    FILE *f = fopen("/proc/stat", "r");
    if (f) {
        unsigned long long v[10] = {0};
        if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) >= 4) {
            unsigned long long idle = v[3] + v[4], total = 0;
            for (int i = 0; i < 8; i++) total += v[i];
            unsigned long long ut = 0, st = 0;
            FILE *g = fopen("/proc/self/stat", "r");
            if (g) {
                char buf[1024];
                if (fgets(buf, sizeof buf, g)) {
                    char *p = strrchr(buf, ')');
                    // fields after the name: state ppid ... utime (14th) stime (15th)
                    if (p) sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st);
                }
                fclose(g);
            }
            unsigned long long proc = ut + st;
            if (p_total && total > p_total) {
                s->cpu_total_pct = 100.0f * (float)((total - p_total) - (idle - p_idle)) / (float)(total - p_total);
                s->cpu_game_pct = 100.0f * (float)(proc - p_proc) / (float)(total - p_total);
            }
            p_idle = idle, p_total = total, p_proc = proc;
        }
        fclose(f);
    }
    (void)dt;
    f = fopen("/proc/meminfo", "r");
    if (f) {
        char k[64];
        unsigned long long val, total = 0, avail = 0;
        while (fscanf(f, "%63s %llu kB\n", k, &val) == 2) {
            if (!strcmp(k, "MemTotal:")) total = val;
            if (!strcmp(k, "MemAvailable:")) avail = val;
        }
        fclose(f);
        if (total) s->ram_total_mb = total / 1024.0f, s->ram_used_mb = (total - avail) / 1024.0f;
    }
    f = fopen("/proc/self/statm", "r");
    if (f) {
        unsigned long long sz, rss;
        if (fscanf(f, "%llu %llu", &sz, &rss) == 2) s->ram_game_mb = (float)(rss * (unsigned long long)sysconf(_SC_PAGESIZE) >> 20);
        fclose(f);
    }
    s->cpu_temp_c = cpu_temp_linux(&s->cpu_temp_source);
    if (!nv.ok) {
        // (no amdgpu: Mali and other devfreq GPUs. Decided by the device, not by gpu_pct: once a devfreq read had set it,
        // a gpu_pct < 0 test stopped every later read, and load, clock and temperature froze at their first values)
        if (!amdgpu_sample(s)) devfreq_gpu_sample(s);
    }
}
#endif  // __APPLE__
#endif

// ------------------------------------------------------------------ sampler thread
static float g_cost_all_ms, g_cost_clock_out_ms;  // (g_lock) the slowest sample since perfmon_sample_cost, and its clock read

// How long the slowest reading of the machine's numbers took since the last call, ms, and the slowest read of the
// processor's clock in it: a machine where they are slow shows it in its log.
void perfmon_sample_cost(float *all_ms, float *clock_ms) {
    pthread_mutex_lock(&g_lock);
    *all_ms = g_cost_all_ms, *clock_ms = g_cost_clock_out_ms;
    g_cost_all_ms = g_cost_clock_out_ms = 0;
    pthread_mutex_unlock(&g_lock);
}

static void *sampler(void *arg) {
    (void)arg;
    PerfStats s;
    memset(&s, 0, sizeof s);
    s.cpu_temp_c = s.cpu_clock_mhz = s.gpu_pct = s.gpu_temp_c = s.gpu_power_w = s.gpu_clock_mhz = s.vram_used_mb = s.vram_total_mb = -1;
    cpu_name(s.cpu_name, sizeof s.cpu_name);
    uint64_t last = plat_now_ns();
    for (;;) {
        uint64_t now = plat_now_ns();
        // Do not retain another adapter's readings when identity arrives late or a sensor becomes unavailable.
        s.gpu_name[0] = 0;
        s.gpu_pct = s.gpu_temp_c = s.gpu_power_w = s.gpu_clock_mhz = s.vram_used_mb = s.vram_total_mb = -1;
        platform_sample(&s, (now - last) / 1e9);
        nvml_sample(&s);
#ifdef _WIN32
        pdh_sample(&s);
        adl_sample(&s);  // (after PDH: an AMD GPU's numbers replace its)
#endif
        last = now;
        float cost = (float)((double)(plat_now_ns() - now) / 1e6);
        pthread_mutex_lock(&g_lock);
        if (cost > g_cost_all_ms) g_cost_all_ms = cost;
        if (g_cost_clock_ms > g_cost_clock_out_ms) g_cost_clock_out_ms = g_cost_clock_ms;
        g_cost_clock_ms = 0;
        if (s.vram_total_mb < 0 && g_vram_total_mb) s.vram_total_mb = (float)g_vram_total_mb;
        PerfStats keep = g_stats;
        g_stats = s;
        memcpy(g_stats.frame_ms, keep.frame_ms, sizeof keep.frame_ms);
        pthread_mutex_unlock(&g_lock);
        plat_sleep_until_ns(plat_now_ns() + 500000000ull);
    }
    return NULL;
}

void perfmon_set_vram_total(uint64_t mb) {
    pthread_mutex_lock(&g_lock);
    g_vram_total_mb = mb;
    pthread_mutex_unlock(&g_lock);
}

void perfmon_set_gpu_hint(const char *n) {
    pthread_mutex_lock(&g_lock);
    snprintf(g_gpu_hint, sizeof g_gpu_hint, "%s", n ? n : "");
#ifdef __linux__
    g_gpu_drm_major = g_gpu_drm_minor = -1;
#elif defined(_WIN32)
    g_pdh_gpu = (PdhGpu){0};
#endif
    pthread_mutex_unlock(&g_lock);
}

#ifdef __linux__
void perfmon_set_gpu_drm(int major, int minor) {
    pthread_mutex_lock(&g_lock);
    g_gpu_drm_major = major;
    g_gpu_drm_minor = minor;
    pthread_mutex_unlock(&g_lock);
}
#endif

void perfmon_snapshot(PerfStats *out) {
    static bool started;
    if (!started) {
        started = true;
        g_stats.cpu_temp_c = g_stats.cpu_clock_mhz = g_stats.gpu_pct = g_stats.gpu_temp_c = g_stats.gpu_power_w = -1;
        g_stats.gpu_clock_mhz = g_stats.vram_used_mb = g_stats.vram_total_mb = -1;
        pthread_t th;
        pthread_create(&th, NULL, sampler, NULL);
        pthread_detach(th);
    }
    pthread_mutex_lock(&g_lock);
    frames_summary(&g_stats);
    *out = g_stats;
    pthread_mutex_unlock(&g_lock);
}
