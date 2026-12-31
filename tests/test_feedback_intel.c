// runtime/nvn/vulkan/feedback_intel.h: only the Intel graphics a player has seen draw right with feedback loops get them
// by default (#1986); every other one keeps the copies, and other makers' cards aren't its business.
#include <stdio.h>
#include "nvn/vulkan/feedback_intel.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static bool copies(uint32_t vendor, bool integrated, const char *name, VkDriverId driver, int major, int minor, int patch) {
    VkPhysicalDeviceProperties p = {.vendorID = vendor, .driverVersion = VK_MAKE_API_VERSION(0, major, minor, patch),
        .deviceType = integrated ? VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU : VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU};
    snprintf(p.deviceName, sizeof p.deviceName, "%s", name);
    return feedback_intel_copies(&p, driver);
}

int main(void) {
    const VkDriverId mesa = VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, windows = VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
    const char *iris = "Intel(R) Iris(R) Xe Graphics (RPL-P)";
    CHECK(!copies(0x8086, true, iris, mesa, 25, 2, 8));  // (the report's)
    CHECK(!copies(0x8086, true, iris, mesa, 25, 2, 99) && !copies(0x8086, true, iris, mesa, 25, 3, 0));  // (99: 25.3.0-devel)
    CHECK(!copies(0x8086, true, "Intel(R) Iris(R) Xe Graphics (TGL GT2)", mesa, 26, 0, 1));
    CHECK(copies(0x8086, true, iris, mesa, 25, 2, 7) && copies(0x8086, true, iris, mesa, 24, 3, 9));
    CHECK(copies(0x8086, true, "Intel(R) Iris(R) Plus Graphics (ICL GT2)", mesa, 26, 0, 0));  // (#342)
    CHECK(copies(0x8086, true, "Intel(R) UHD Graphics (TGL GT1)", mesa, 26, 0, 0));
    CHECK(copies(0x8086, true, "Intel(R) Arc(tm) Graphics (MTL)", mesa, 26, 0, 0));
    CHECK(copies(0x8086, false, "Intel(R) Arc(tm) A770 Graphics (DG2)", mesa, 26, 0, 0));
    CHECK(copies(0x8086, false, "Intel(R) Iris(R) Xe MAX Graphics (DG1)", mesa, 26, 0, 0));
    CHECK(copies(0x8086, true, "Intel(R) Iris(R) Xe Graphics", windows, 101, 7088, 0));  // (#352, #399, #1421)
    CHECK(copies(0x8086, false, "Intel(R) Arc(TM) A770 Graphics", windows, 101, 9175, 0));
    CHECK(!copies(0x10DE, false, "NVIDIA GeForce RTX 3060", VK_DRIVER_ID_NVIDIA_PROPRIETARY, 1, 0, 0));
    CHECK(!copies(0x1002, true, "AMD Custom GPU 0405 (RADV VANGOGH)", VK_DRIVER_ID_MESA_RADV, 25, 2, 0));
    printf("feedback loops on Intel: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
