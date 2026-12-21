// Vulkan adapter indices follow the startup log's zero-based enumeration.
#pragma once
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// -1 is automatic; reject malformed values rather than accidentally selecting GPU 0.
static inline int gpu_index_parse(const char *value) {
    if (!value || !*value || !strcmp(value, "auto")) return -1;
    for (const char *p = value; *p; p++) if (*p < '0' || *p > '9') return -1;
    char *end;
    errno = 0;
    long index = strtol(value, &end, 10);
    return errno || *end || index > INT_MAX ? -1 : (int)index;
}

// Windows' graphics adapters beside Vulkan's devices, in the log (device.c). A hybrid laptop's RTX 3060 that no Vulkan
// driver offered left the game on its Intel UHD, the only device listed, whose driver then crashed (#1806); whether
// Windows had the card at all (a hidden one) or not (switched off) the log could not tell. The Vulkan device of a
// Windows adapter: the one with its LUID, or with its name where a driver gave no LUID (0); -1: none. Microsoft's own
// adapters (remote and indirect displays, vendor 0x1414) have no Vulkan driver: -2, not looked for.
#define GPU_VENDOR_MICROSOFT 0x1414
static inline int gpu_adapter_vulkan(unsigned vendor, uint64_t luid, const char *name, int nvk, const uint64_t *vk_luid,
                                     const char *const *vk_name) {
    if (vendor == GPU_VENDOR_MICROSOFT) return -2;
    for (int i = 0; i < nvk; i++) if (luid && vk_luid[i] == luid) return i;
    for (int i = 0; i < nvk; i++) if (!vk_luid[i] && !strcmp(vk_name[i], name)) return i;
    return -1;
}

// A graphics card (its own video memory, 512 MB or more) that Windows has and no Vulkan driver offered: its name goes
// in the log with where a hybrid laptop chooses the GPU for a program
static inline bool gpu_adapter_hidden(int vk_index, uint64_t vram_mb) { return vk_index == -1 && vram_mb >= 512; }
