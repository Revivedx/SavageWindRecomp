// Which Intel graphics take the copies of a target a draw samples while it writes it, and which the feedback loops
// (device.c, exec.c resolve_feedback). Loops drew wrong pictures on Intel's Windows driver: UHD and Iris Xe
// (#352, #399) and an Arc A770 (#1421), and an Ice Lake on Mesa had one that was never explained (#342), so Intel takes the
// copies. On a laptop they cost a tenth of the frame rate, and one is known to draw right without them: an Iris Xe (Raptor
// Lake-P) on Linux with Mesa 25.2.8, 20 minutes of play and 10 to 11 % faster on three routes, by a player's report (#1986).
// We have no Intel card to try. So: integrated Iris Xe, Mesa's driver, from that version on. tests/test_feedback_intel.c.
#pragma once
#include <stdbool.h>
#include <string.h>
#include <vulkan/vulkan.h>

// (Mesa's driverVersion is its own major.minor.patch. Its names: "Intel(R) Iris(R) Xe Graphics (RPL-P)", "(TGL GT2)", "(ADL
// GT2)"; the ones with fewer units are UHD Graphics, the card of the same generation Iris(R) Xe MAX, and not integrated)
static inline bool feedback_intel_copies(const VkPhysicalDeviceProperties *p, VkDriverId driver) {
    if (p->vendorID != 0x8086) return false;
    return !(driver == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA && p->deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
             strstr(p->deviceName, "Iris(R) Xe") && p->driverVersion >= VK_MAKE_API_VERSION(0, 25, 2, 8));
}
