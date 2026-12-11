#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../runtime/nvn/vulkan/hdr_session.h"

enum { T_HDR_AUTO = 0, T_HDR_ON = 1, T_HDR_OFF = 2 };

static void test_gamescope_detection(void) {
    assert(hdr_env_is_gamescope("gamescope-0", NULL));
    assert(hdr_env_is_gamescope("gamescope-0", "KDE"));
    assert(hdr_env_is_gamescope(NULL, "gamescope"));
    assert(hdr_env_is_gamescope("", "gamescope-session"));
    assert(!hdr_env_is_gamescope(NULL, NULL));
    assert(!hdr_env_is_gamescope("", ""));
    assert(!hdr_env_is_gamescope(NULL, "KDE"));
    assert(!hdr_env_is_gamescope("", "GNOME"));
}

static void test_wsi_status(void) {
    assert(hdr_linux_gamescope_wsi_status("1", NULL) == HDR_GS_WSI_ENABLED);
    assert(hdr_linux_gamescope_wsi_status("1", "0") == HDR_GS_WSI_ENABLED);
    assert(hdr_linux_gamescope_wsi_status(NULL, NULL) == HDR_GS_WSI_UNSET);
    assert(hdr_linux_gamescope_wsi_status(NULL, "0") == HDR_GS_WSI_UNSET);
    assert(hdr_linux_gamescope_wsi_status("0", NULL) == HDR_GS_WSI_DISABLED);
    assert(hdr_linux_gamescope_wsi_status("", NULL) == HDR_GS_WSI_DISABLED);
    assert(hdr_linux_gamescope_wsi_status("1", "1") == HDR_GS_WSI_DISABLED_BY_FLAG);
    assert(hdr_linux_gamescope_wsi_status(NULL, "1") == HDR_GS_WSI_DISABLED_BY_FLAG);
    assert(strcmp(hdr_linux_gamescope_wsi_name(HDR_GS_WSI_ENABLED), "1") == 0);
    assert(strcmp(hdr_linux_gamescope_wsi_name(HDR_GS_WSI_UNSET), "unset") == 0);
}

static void test_surface_probe_policy(void) {
    // Desktop Mode Wayland / plain X11: never probe Vulkan surface to infer HDR_AUTO
    assert(!hdr_linux_should_probe_surface("wayland", false, false, false, true));
    assert(!hdr_linux_should_probe_surface("wayland", false, true, true, true));
    assert(!hdr_linux_should_probe_surface("x11", false, false, false, true));

    // Gamescope XWayland ("x11"): always probe when colorspace extension exists
    assert(hdr_linux_should_probe_surface("x11", true, false, false, true));
    assert(hdr_linux_should_probe_surface("x11", true, false, true, true));
    assert(hdr_linux_should_probe_surface("x11", true, true, true, true));
    assert(!hdr_linux_should_probe_surface("x11", true, false, false, false));

    // Gamescope --expose-wayland ("wayland"): probe only if SDL lacks compositor HDR metadata
    assert(hdr_linux_should_probe_surface("wayland", true, false, false, true));
    assert(!hdr_linux_should_probe_surface("wayland", true, false, true, true));
    assert(!hdr_linux_should_probe_surface("wayland", true, true, true, true));
}

static void test_session_decisions(void) {
    HdrLinuxDecision d;

    // 1. Desktop Mode Wayland (non-Gamescope): Auto follows SDL display HDR (never surface ST2084 alone)
    d = hdr_linux_session_decide(T_HDR_AUTO, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "wayland", false, true, false, true);
    assert(d.want_hdr && d.display_hdr && !d.blocked_x11);
    d = hdr_linux_session_decide(T_HDR_AUTO, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "wayland", false, false, true, true);
    assert(!d.want_hdr && !d.display_hdr && !d.blocked_x11);
    d = hdr_linux_session_decide(T_HDR_ON, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "wayland", false, false, false, true);
    assert(d.want_hdr && !d.display_hdr && !d.blocked_x11);
    d = hdr_linux_session_decide(T_HDR_OFF, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "wayland", false, true, true, true);
    assert(!d.want_hdr && d.display_hdr && !d.blocked_x11);

    // 2. Plain X11 (non-Gamescope): blocked for Auto and On
    d = hdr_linux_session_decide(T_HDR_AUTO, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "x11", false, false, false, true);
    assert(!d.want_hdr && !d.blocked_x11);
    d = hdr_linux_session_decide(T_HDR_ON, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "x11", false, false, false, true);
    assert(!d.want_hdr && d.blocked_x11);

    // 3. Gamescope XWayland ("x11"): external/non-Deck-OLED (SDL false) + Gamescope WSI ST2084 exposed
    d = hdr_linux_session_decide(T_HDR_AUTO, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "x11", true, false, true, true);
    assert(d.want_hdr && d.display_hdr && !d.blocked_x11);
    d = hdr_linux_session_decide(T_HDR_ON, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "x11", true, false, true, true);
    assert(d.want_hdr && d.display_hdr && !d.blocked_x11);
    d = hdr_linux_session_decide(T_HDR_OFF, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "x11", true, false, true, true);
    assert(!d.want_hdr && d.display_hdr && !d.blocked_x11);

    // 4. Gamescope XWayland ("x11"): Steam Deck OLED (SDL true) + WSI active
    d = hdr_linux_session_decide(T_HDR_AUTO, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "x11", true, true, true, true);
    assert(d.want_hdr && d.display_hdr && !d.blocked_x11);

    // 5. Gamescope XWayland ("x11"): HDR off in Gamescope or WSI missing (no ST2084, SDL false)
    d = hdr_linux_session_decide(T_HDR_AUTO, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "x11", true, false, false, true);
    assert(!d.want_hdr && !d.display_hdr && !d.blocked_x11);
    // HDR_ON is not blocked by X11 gate, so create_swapchain logs Gamescope-specific diagnostics and falls back to SDR
    d = hdr_linux_session_decide(T_HDR_ON, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "x11", true, false, false, true);
    assert(d.want_hdr && !d.display_hdr && !d.blocked_x11);

    // 6. Gamescope --expose-wayland ("wayland")
    d = hdr_linux_session_decide(T_HDR_AUTO, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "wayland", true, false, true, true);
    assert(d.want_hdr && d.display_hdr && !d.blocked_x11);
    d = hdr_linux_session_decide(T_HDR_AUTO, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "wayland", true, false, false, true);
    assert(!d.want_hdr && !d.display_hdr && !d.blocked_x11);

    // 7. Missing VK_EXT_swapchain_colorspace: never wants HDR
    d = hdr_linux_session_decide(T_HDR_ON, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "x11", true, true, true, false);
    assert(!d.want_hdr);
    d = hdr_linux_session_decide(T_HDR_ON, T_HDR_AUTO, T_HDR_ON, T_HDR_OFF, "wayland", false, true, true, false);
    assert(!d.want_hdr);
}

static void test_swapchain_format_ordering(void) {
    // Gamescope WSI / driver listing A2R10G10B10 before A2B10G10R10: must still prefer A2B10G10R10 first
    // (avoids ValveSoftware/gamescope#2584 on NVIDIA) while keeping A2R10G10B10 as second fallback.
    const VkSurfaceFormatKHR mixed[] = {
        {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT},
        {VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT},
        {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT},
    };
    VkSurfaceFormatKHR out[2];
    uint32_t n = hdr_collect_swapchain_formats(mixed, (uint32_t)(sizeof mixed / sizeof mixed[0]), out);
    assert(n == 2);
    assert(out[0].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    assert(out[0].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT);
    assert(out[1].format == VK_FORMAT_A2R10G10B10_UNORM_PACK32);
    assert(out[1].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT);

    // Only A2R10G10B10 ST2084 present
    const VkSurfaceFormatKHR only_argb[] = {
        {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT},
    };
    n = hdr_collect_swapchain_formats(only_argb, 2, out);
    assert(n == 1);
    assert(out[0].format == VK_FORMAT_A2R10G10B10_UNORM_PACK32);

    // SDR only
    const VkSurfaceFormatKHR sdr_only[] = {
        {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    };
    n = hdr_collect_swapchain_formats(sdr_only, 2, out);
    assert(n == 0);
}

int main(void) {
    test_gamescope_detection();
    test_wsi_status();
    test_surface_probe_policy();
    test_session_decisions();
    test_swapchain_format_ordering();
    puts("HDR session & Gamescope WSI policy: PASS (synthetic checks)");
    return 0;
}
