#ifndef SW_HDR_SESSION_H
#define SW_HDR_SESSION_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <vulkan/vulkan.h>

// Read-only classification of Gamescope's implicit Vulkan WSI layer env gates
// (VkLayer_FROG_gamescope_wsi.json: enable_environment ENABLE_GAMESCOPE_WSI=1,
// disable_environment DISABLE_GAMESCOPE_WSI=1).
enum {
    HDR_GS_WSI_ENABLED = 0,          // ENABLE_GAMESCOPE_WSI=1 and DISABLE_GAMESCOPE_WSI != 1
    HDR_GS_WSI_UNSET = 1,            // ENABLE_GAMESCOPE_WSI not set
    HDR_GS_WSI_DISABLED = 2,         // ENABLE_GAMESCOPE_WSI set to non-1 (e.g. 0)
    HDR_GS_WSI_DISABLED_BY_FLAG = 3  // DISABLE_GAMESCOPE_WSI=1
};

typedef struct {
    bool want_hdr;     // final HDR10 swapchain decision (before surface format availability check)
    bool display_hdr;  // effective display HDR state (SDL display HDR or Gamescope WSI HDR10)
    bool blocked_x11;  // HDR was requested, but blocked by a plain non-Gamescope X11/other driver
} HdrLinuxDecision;

static inline bool hdr_env_is_gamescope(const char *gamescope_wayland_display, const char *xdg_current_desktop) {
    if (gamescope_wayland_display && *gamescope_wayland_display) return true;
    return xdg_current_desktop && strstr(xdg_current_desktop, "gamescope") != NULL;
}

static inline int hdr_linux_gamescope_wsi_status(const char *enable_gamescope_wsi, const char *disable_gamescope_wsi) {
    if (disable_gamescope_wsi && !strcmp(disable_gamescope_wsi, "1")) return HDR_GS_WSI_DISABLED_BY_FLAG;
    if (!enable_gamescope_wsi) return HDR_GS_WSI_UNSET;
    if (!strcmp(enable_gamescope_wsi, "1")) return HDR_GS_WSI_ENABLED;
    return HDR_GS_WSI_DISABLED;
}

static inline const char *hdr_linux_gamescope_wsi_name(int status) {
    switch (status) {
    case HDR_GS_WSI_ENABLED: return "1";
    case HDR_GS_WSI_UNSET: return "unset";
    case HDR_GS_WSI_DISABLED_BY_FLAG: return "disabled (DISABLE_GAMESCOPE_WSI=1)";
    default: return "disabled";
    }
}

static inline bool hdr_linux_should_probe_surface(const char *video_driver, bool is_gamescope,
                                                  bool sdl_display_hdr, bool sdl_hdr_known, bool cs_ext) {
    if (!is_gamescope || !cs_ext) return false;
    bool is_wayland = video_driver && !strcmp(video_driver, "wayland");
    // On Gamescope XWayland ("x11"), SDL3 does not expose HDR properties for external/non-Deck-OLED
    // displays, while VK_LAYER_FROG_gamescope_wsi exposes ST2084 iff GAMESCOPE_HDR_OUTPUT_FEEDBACK != 0.
    if (!is_wayland) return true;
    // On Gamescope --expose-wayland ("wayland"), trust SDL when the compositor sent color metadata;
    // otherwise probe the surface so Gamescope WSI / future Wayland color support can be detected.
    return !sdl_display_hdr && !sdl_hdr_known;
}

static inline HdrLinuxDecision hdr_linux_session_decide(int hdr_setting, int hdr_auto_value, int hdr_on_value,
                                                        int hdr_off_value, const char *video_driver, bool is_gamescope,
                                                        bool sdl_display_hdr, bool surface_hdr10, bool cs_ext) {
    HdrLinuxDecision d = {0};
    bool is_wayland = video_driver && !strcmp(video_driver, "wayland");
    bool display_hdr = sdl_display_hdr || (is_gamescope && surface_hdr10);
    bool on = display_hdr;
    if (hdr_setting == hdr_on_value) on = true;
    if (hdr_setting == hdr_off_value) on = false;
    (void)hdr_auto_value;
    if (video_driver && video_driver[0] && !is_wayland && !is_gamescope) {
        d.blocked_x11 = on;
        on = false;
    }
    d.display_hdr = display_hdr;
    d.want_hdr = on && cs_ext;
    return d;
}

// Collect HDR10 ST2084 candidates in preference order: A2B10G10R10 first (universal across
// AMD/Intel/NVIDIA/Windows and avoids ValveSoftware/gamescope#2584 where NVIDIA refuses
// A2R10G10B10 advertised by Gamescope WSI), A2R10G10B10 second as fallback.
static inline uint32_t hdr_collect_swapchain_formats(const VkSurfaceFormatKHR *fmts, uint32_t nf,
                                                     VkSurfaceFormatKHR out[2]) {
    uint32_t n = 0;
    const VkFormat pref[2] = {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32};
    for (int p = 0; p < 2; p++) {
        for (uint32_t i = 0; i < nf; i++) {
            if (fmts[i].format == pref[p] && fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) {
                out[n++] = fmts[i];
                break;
            }
        }
    }
    return n;
}
#endif
