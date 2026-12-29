// NVIDIA Reflex (Video > NVIDIA Reflex): the driver's low latency mode, VK_NV_low_latency2, written from the Vulkan
// specification.
//
// Where the delay comes from: the game's render thread presents (objects.c nvnQueuePresentTexture) and only then lets
// the next frame begin. The frame's command lists are translated on the queue thread, submitted by the recorder
// (record.c) and drawn by the GPU while the game goes on with the next frame. When the GPU is the slower side, frames
// wait in that line; with a frame rate cap the frame waits in present_pace after the game made it, before it goes out.
// Either way what the player pressed reaches the screen later than the frame's own work needs. With Reflex on, the
// driver's sleep (vkLatencySleepNV) holds the game at the start of each frame instead, until a frame started then
// reaches the GPU as it gets free, and no sooner than the pacer's interval after the last one (framepace_period_ns:
// the drawn frame's, so the menus, the 30 fps cap and frame generation are followed as the pacer follows them).
// present_pace keeps its grid for the game's clock but leaves the wait to the sleep (backend_frame_paced): the frame
// would otherwise wait there after it was made, the delay this takes away.
// On + Boost also asks the driver to keep the GPU's clocks up.
// A driver whose sleep doesn't hold the interval is told by its frames, and present_pace waits again (reflex_hold.h).
//
// Each frame the game draws gets an id (a multiple of 8) at its start, and it goes with the frame: with its command
// lists and its present through the queue (objects.c QOp.frame), on its submissions (VkLatencySubmissionPresentIdNV,
// record.c), on its present (VkPresentIdKHR, device.c queue_present), and the markers name it: simulation start and
// end on the game's render thread, render submit start and end on the queue thread, present start and end where it
// is presented. Frame generation's frames carry no id of Reflex's (the gap of 8 leaves room for the present timing's
// ids, SAVAGEWIND_LOG_PRESENT, which number every present). The driver reports each frame's times
// (vkGetLatencyTimingsNV).
//
// Off (the default): no call to the extension, and nothing chained to the swapchain, the submissions or the presents.
// The device has the extension enabled where the driver offers it (unused, it does nothing).
// SAVAGEWIND_REFLEX=<0|1|2>: over the setting (tests). SAVAGEWIND_REFLEX_NO_HOLD=1: the driver is asked for no
// interval, as if it didn't hold it (tests). SAVAGEWIND_REFLEX_STATS=<frames>: the markers and the driver's
// reports with Reflex off too (the swapchain is made with latency reports on), and every <frames> drawn frames a
// "[reflex]" line: frames reported, how many with all six markers, the mean and 99th percentile of simulation start to
// present end and to the end of the frame's GPU work.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "reflex_hold.h"
#include "vk.h"
#include "../../framepace.h"
#include "../../settings.h"
#include "../output_scale.h"

#ifdef VK_NV_low_latency2
static PFN_vkSetLatencySleepModeNV set_sleep_mode;
static PFN_vkLatencySleepNV latency_sleep;
static PFN_vkSetLatencyMarkerNV set_marker;
static PFN_vkGetLatencyTimingsNV get_timings;

// The calls name the swapchain, which vkAcquireNextImageKHR and vkQueuePresentKHR take for themselves (externally
// synchronized), from other threads: each holds the swapchain's lock (device.c vk_swapchain_lock), as those do. "(sc)":
// read or written under it.
static VkSwapchainKHR lat_sc;  // (sc) the swapchain, made with latency reports on; NULL: none, or being made again
static bool sc_latency;        // the swapchain now was made with them (the thread that makes swapchains)
static int mode_set = -1;      // (sc) what vkSetLatencySleepModeNV was last told for lat_sc
static uint32_t iv_set;
static VkSemaphore sleep_sem;  // the sleep's timeline semaphore
static uint64_t sleep_val;     // (sc)
static uint64_t frame_id;      // (render thread) the last frame's id
static ReflexHold hold;        // (render thread) whether the sleep keeps the interval
static bool paced;             // (render thread) the sleep held its start: present_pace leaves the wait to it
static _Atomic uint64_t submit_id;  // (queue thread) the frame its submissions belong to

bool reflex_available(void) { return g_vk.low_latency; }

// REFLEX_*: the setting, or SAVAGEWIND_REFLEX; Off where the driver has no VK_NV_low_latency2
int vk_reflex_mode(void) {
    static int forced = -2;
    if (forced == -2) forced = getenv("SAVAGEWIND_REFLEX") ? atoi(getenv("SAVAGEWIND_REFLEX")) : -1;
    int m = forced >= 0 ? forced : g_settings.reflex;
    return g_vk.low_latency && m > REFLEX_OFF && m < REFLEX_COUNT ? m : REFLEX_OFF;
}

static int stats_every(void) {
    static int n = -1;
    if (n < 0) n = getenv("SAVAGEWIND_REFLEX_STATS") && atoi(getenv("SAVAGEWIND_REFLEX_STATS")) > 0
                       ? atoi(getenv("SAVAGEWIND_REFLEX_STATS")) : 0;
    return g_vk.low_latency ? n : 0;
}

bool vk_reflex_latency_wanted(void) { return vk_reflex_mode() || stats_every(); }
bool vk_reflex_swapchain_stale(void) { return g_vk.swapchain && sc_latency != vk_reflex_latency_wanted(); }

void vk_reflex_init(void) {
    if (!g_vk.low_latency) return;
    set_sleep_mode = (PFN_vkSetLatencySleepModeNV)vkGetDeviceProcAddr(g_vk.dev, "vkSetLatencySleepModeNV");
    latency_sleep = (PFN_vkLatencySleepNV)vkGetDeviceProcAddr(g_vk.dev, "vkLatencySleepNV");
    set_marker = (PFN_vkSetLatencyMarkerNV)vkGetDeviceProcAddr(g_vk.dev, "vkSetLatencyMarkerNV");
    get_timings = (PFN_vkGetLatencyTimingsNV)vkGetDeviceProcAddr(g_vk.dev, "vkGetLatencyTimingsNV");
    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    if (!set_sleep_mode || !latency_sleep || !set_marker || !get_timings ||
        vkCreateSemaphore(g_vk.dev, &si, NULL, &sleep_sem) != VK_SUCCESS) {
        LOG("[reflex] VK_NV_low_latency2 is enabled but its functions are missing: not available\n");
        g_vk.low_latency = false;
    }
}

void vk_reflex_swapchain(VkSwapchainKHR sc, bool latency) {
    vk_swapchain_lock();
    lat_sc = latency ? sc : VK_NULL_HANDLE;
    sc_latency = latency && sc;
    mode_set = -1;  // (a new swapchain is told the mode again)
    vk_swapchain_unlock();
}

static void mark_locked(VkSwapchainKHR sc, uint64_t id, VkLatencyMarkerNV m) {
    VkSetLatencyMarkerInfoNV mi = {.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, .presentID = id, .marker = m};
    set_marker(g_vk.dev, sc, &mi);
}

static void lat_mark(uint64_t id, VkLatencyMarkerNV marker) {
    if (!id) return;
    vk_swapchain_lock();
    if (lat_sc) mark_locked(lat_sc, id, marker);
    vk_swapchain_unlock();
}

// (the caller presents: it holds the swapchain's lock)
void vk_reflex_present_marker(VkSwapchainKHR sc, uint64_t id, bool end) {
    if (lat_sc && sc == lat_sc)
        mark_locked(sc, id, end ? VK_LATENCY_MARKER_PRESENT_END_NV : VK_LATENCY_MARKER_PRESENT_START_NV);
}

uint64_t vk_reflex_submit_id(void) { return atomic_load_explicit(&submit_id, memory_order_relaxed); }

// ---- the driver's reports (SAVAGEWIND_REFLEX_STATS)
#define ST_MAX 4096
static double st_present[ST_MAX], st_gpu[ST_MAX];
static int st_np, st_ng, st_frames, st_reported, st_matched;
static uint64_t st_last;  // the newest frame already counted

static int dcmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
static void mean_p99(double *v, int n, double *mean, double *p99) {
    double s = 0;
    for (int i = 0; i < n; i++) s += v[i];
    qsort(v, (size_t)n, sizeof *v, dcmp);
    *mean = n ? s / n : 0;
    *p99 = n ? v[n * 99 / 100] : 0;
}

static void stats_collect(void) {
    static VkLatencyTimingsFrameReportNV r[64];
    VkGetLatencyMarkerInfoNV gi = {.sType = VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV};
    vk_swapchain_lock();
    if (lat_sc) {
        get_timings(g_vk.dev, lat_sc, &gi);  // (how many it has)
        if (gi.timingCount > 64) gi.timingCount = 64;
        for (uint32_t i = 0; i < gi.timingCount; i++)
            r[i] = (VkLatencyTimingsFrameReportNV){.sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV};
        gi.pTimings = r;
        if (gi.timingCount) get_timings(g_vk.dev, lat_sc, &gi);
    }
    vk_swapchain_unlock();
    uint64_t newest = st_last;
    for (uint32_t i = 0; i < gi.timingCount; i++) {
        const VkLatencyTimingsFrameReportNV *t = &r[i];
        if (t->presentID <= st_last || !t->presentEndTimeUs) continue;  // (counted already, or not presented yet)
        if (t->presentID > newest) newest = t->presentID;
        st_reported++;
        st_matched += t->simStartTimeUs && t->simEndTimeUs && t->renderSubmitStartTimeUs && t->renderSubmitEndTimeUs &&
                      t->presentStartTimeUs && t->presentEndTimeUs;
        if (!t->simStartTimeUs) continue;
        if (t->presentEndTimeUs > t->simStartTimeUs && st_np < ST_MAX)
            st_present[st_np++] = (t->presentEndTimeUs - t->simStartTimeUs) / 1e3;
        if (t->gpuRenderEndTimeUs > t->simStartTimeUs && st_ng < ST_MAX)
            st_gpu[st_ng++] = (t->gpuRenderEndTimeUs - t->simStartTimeUs) / 1e3;
    }
    st_last = newest;
}

static void stats_frame(int every, int mode, uint32_t iv) {
    st_frames++;
    if (st_frames % 16 == 0) stats_collect();  // (the driver keeps the last 64 frames)
    if (st_frames < every) return;
    double pm, pp, gm, gp;
    mean_p99(st_present, st_np, &pm, &pp);
    mean_p99(st_gpu, st_ng, &gm, &gp);
    static const char *const names[REFLEX_COUNT] = {"off", "on", "on + boost"};
    LOG("[reflex] %s, minimum interval %u us: %d frames, %d reported, %d with all markers (%.0f%%); simulation start to "
        "present end %.2f ms (p99 %.2f), to GPU end %.2f ms (p99 %.2f)\n", names[mode], iv, st_frames, st_reported,
        st_matched, st_frames ? 100.0 * st_matched / st_frames : 0.0, pm, pp, gm, gp);
    st_frames = st_reported = st_matched = st_np = st_ng = 0;
}

// "[reflex]" when the mode or its interval changes: off, not available, on with its interval
static void state_log(int mode, uint32_t iv) {
    static int last_mode = -2;
    static uint32_t last_iv;
    int now = !g_vk.low_latency ? -1 : mode;
    if (now == last_mode && (!mode || iv == last_iv)) return;
    last_mode = now, last_iv = iv;
    if (now < 0) LOG("[reflex] not available (the driver has no VK_NV_low_latency2)\n");
    else if (!mode) LOG("[reflex] off%s\n", stats_every() ? " (latency reports on: SAVAGEWIND_REFLEX_STATS)" : "");
    else LOG("[reflex] %s, minimum interval %u us\n", mode == REFLEX_BOOST ? "on + boost" : "on", iv);
}

bool backend_latency_on(void) { return vk_reflex_latency_wanted(); }

// The game's render thread, after a present: Reflex's sleep, then the next frame's simulation start. Its id (0: none)
uint64_t backend_frame_start(void) {
    int mode = vk_reflex_mode(), every = stats_every();
    uint32_t iv = mode ? (uint32_t)(framepace_period_ns() / 1000) : 0;
    state_log(mode, iv);
    paced = false;
    if (!mode) hold = (ReflexHold){0};
    if (!mode && !every) return 0;
    vk_swapchain_lock();
    VkSwapchainKHR sc = lat_sc;
    if (!sc) {  // (being made again, or not yet with latency reports: frame_begin makes it so)
        vk_swapchain_unlock();
        return 0;
    }
    if (mode != mode_set || iv != iv_set) {
        static int no_hold = -1;
        if (no_hold < 0) no_hold = getenv("SAVAGEWIND_REFLEX_NO_HOLD") != NULL;
        VkLatencySleepModeInfoNV mi = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, .lowLatencyMode = mode != REFLEX_OFF,
                                       .lowLatencyBoost = mode == REFLEX_BOOST, .minimumIntervalUs = no_hold ? 0 : iv};
        VkResult r = set_sleep_mode(g_vk.dev, sc, &mi);
        if (r != VK_SUCCESS) { static int n; if (n++ < 5) LOG("[reflex] vkSetLatencySleepModeNV: %d\n", r); }
        mode_set = mode, iv_set = iv;
    }
    uint64_t wait = 0;
    if (mode) {
        VkLatencySleepInfoNV li = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV, .signalSemaphore = sleep_sem,
                                   .value = sleep_val + 1};
        if (latency_sleep(g_vk.dev, sc, &li) == VK_SUCCESS) wait = ++sleep_val;
    }
    vk_swapchain_unlock();
    // The sleep's signal, in short waits: a swapchain made again meanwhile may never send it (a quarter second at most)
    for (int waited = 0; wait; waited += 5) {
        VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &sleep_sem,
                                  .pValues = &wait};
        VkResult r = vkWaitSemaphores(g_vk.dev, &wi, 5000000ull);
        if (r != VK_TIMEOUT) { paced = r == VK_SUCCESS; break; }
        vk_swapchain_lock();
        bool gone = lat_sc != sc;
        vk_swapchain_unlock();
        if (gone || waited >= 250) {
            static int n;
            if (n++ < 5) LOG("[reflex] the sleep did not end (%s): frame started\n", gone ? "swapchain made again" : "250 ms");
            break;
        }
    }
    if (paced && reflex_hold_frame(&hold, mode, iv, plat_now_ns())) {
        static bool told;
        if (!told) LOG("[reflex] the driver doesn't keep the frame rate limit (%u us between frames): Savage Wind waits itself\n", iv);
        told = true;
    }
    frame_id += 8;
    lat_mark(frame_id, VK_LATENCY_MARKER_SIMULATION_START_NV);
    if (every) stats_frame(every, mode, iv);
    return frame_id;
}

void backend_frame_end(uint64_t frame) { lat_mark(frame, VK_LATENCY_MARKER_SIMULATION_END_NV); }
bool backend_frame_paced(void) { return paced && !hold.ours && vk_reflex_mode(); }

// The queue thread starts on frame's command lists; and has submitted its last (device.c vk_frame_end, its present's)
void backend_frame_submit(uint64_t frame) {
    atomic_store_explicit(&submit_id, frame, memory_order_relaxed);
    lat_mark(frame, VK_LATENCY_MARKER_RENDERSUBMIT_START_NV);
}
void vk_reflex_submit_end(uint64_t frame) { lat_mark(frame, VK_LATENCY_MARKER_RENDERSUBMIT_END_NV); }
#else  // (Vulkan headers before 1.3.268: no Reflex)
bool reflex_available(void) { return false; }
int vk_reflex_mode(void) { return 0; }
bool vk_reflex_latency_wanted(void) { return false; }
bool vk_reflex_swapchain_stale(void) { return false; }
void vk_reflex_init(void) {}
void vk_reflex_swapchain(VkSwapchainKHR sc, bool latency) { (void)sc, (void)latency; }
void vk_reflex_present_marker(VkSwapchainKHR sc, uint64_t id, bool end) { (void)sc, (void)id, (void)end; }
uint64_t vk_reflex_submit_id(void) { return 0; }
bool backend_latency_on(void) { return false; }
uint64_t backend_frame_start(void) { return 0; }
bool backend_frame_paced(void) { return false; }
void backend_frame_end(uint64_t frame) { (void)frame; }
void backend_frame_submit(uint64_t frame) { (void)frame; }
void vk_reflex_submit_end(uint64_t frame) { (void)frame; }
#endif
