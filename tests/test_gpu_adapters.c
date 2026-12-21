// runtime/gpu_select.h: Windows' graphics adapters matched to Vulkan's devices (#1806). A hybrid laptop whose RTX 3060
// no Vulkan driver offered, a laptop whose card is switched off, a desktop, and a driver that gives no LUID.
#include <stdio.h>
#include "gpu_select.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main(void) {
    const uint64_t intel = 0x000100a0, nvidia = 0x0001b2c4;
    // #1806: Windows has both, Vulkan listed only the Intel GPU
    {
        const uint64_t luid[] = {intel};
        const char *name[] = {"Intel(R) UHD Graphics"};
        int k = gpu_adapter_vulkan(0x8086, intel, "Intel(R) UHD Graphics", 1, luid, name);
        CHECK(k == 0 && !gpu_adapter_hidden(k, 128));
        k = gpu_adapter_vulkan(0x10de, nvidia, "NVIDIA GeForce RTX 3060 Laptop GPU", 1, luid, name);
        CHECK(k == -1 && gpu_adapter_hidden(k, 5996));
    }
    // both offered (the NVIDIA one first, as Optimus orders them for a program it runs on it)
    {
        const uint64_t luid[] = {nvidia, intel};
        const char *name[] = {"NVIDIA GeForce RTX 3060 Laptop GPU", "Intel(R) UHD Graphics"};
        CHECK(gpu_adapter_vulkan(0x8086, intel, "Intel(R) UHD Graphics", 2, luid, name) == 1);
        CHECK(gpu_adapter_vulkan(0x10de, nvidia, "NVIDIA GeForce RTX 3060 Laptop GPU", 2, luid, name) == 0);
    }
    // a driver without a LUID: by name; a LUID never matches another device's by name
    {
        const uint64_t luid[] = {0, intel};
        const char *name[] = {"AMD Radeon RX 6600", "Intel(R) UHD Graphics"};
        CHECK(gpu_adapter_vulkan(0x1002, 0x0002aaaa, "AMD Radeon RX 6600", 2, luid, name) == 0);
        CHECK(gpu_adapter_vulkan(0x8086, 0x0003bbbb, "Intel(R) UHD Graphics", 2, luid, name) == -1);
    }
    // Microsoft's adapters and display-only ones: never a hidden card
    {
        const uint64_t luid[] = {nvidia};
        const char *name[] = {"NVIDIA GeForce RTX 3060"};
        int k = gpu_adapter_vulkan(GPU_VENDOR_MICROSOFT, 0x0004cccc, "Microsoft Remote Display Adapter", 1, luid, name);
        CHECK(k == -2 && !gpu_adapter_hidden(k, 0) && !gpu_adapter_hidden(k, 4096));
        k = gpu_adapter_vulkan(0x1234, 0x0005dddd, "Virtual Display Adapter", 1, luid, name);
        CHECK(k == -1 && !gpu_adapter_hidden(k, 0));
    }
    // no Vulkan device at all (the error "no Vulkan device" then follows)
    CHECK(gpu_adapter_vulkan(0x10de, nvidia, "NVIDIA GeForce RTX 3060", 0, NULL, NULL) == -1);
    if (fails) return 1;
    printf("gpu adapters: ok\n");
    return 0;
}
