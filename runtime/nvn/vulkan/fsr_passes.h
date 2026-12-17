// SAVAGEWIND_FSR4_TEST=3 (#1610): where the GPU time of AMD's upscaler library goes, seen from the Vulkan calls it makes
// through the functions fsr_api.cpp hands it (its shaders are AMD's and are not looked into). In the log, "[fsr-pass]":
// the GPU time, size and wave size of each dispatch, the memory types its images and buffers went to, its barriers and
// copies. fsr_api.cpp's test switches between the variants.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

// One of its device functions with the counting in it, NULL: left alone (always, without the test)
PFN_vkVoidFunction fsr_passes_proc(const char *name);
bool fsr_passes_on(void);
// Memory the library got (counted until the next fsr_passes_context)
void fsr_passes_memory(const VkMemoryAllocateInfo *i);
// The device the test runs on; `ns`: a timestamp's tick
void fsr_passes_init(VkDevice dev, VkPhysicalDevice phys, double ns);
// A wave size (32 or 64) this GPU can be told to run compute shaders at
bool fsr_passes_wave_ok(uint32_t wave);
// Before a context is made: `wave` for its pipelines that AMD's library asks no size for (0: none)
void fsr_passes_context(uint32_t wave);
// vkCreateComputePipelines with that wave size
VkResult fsr_passes_pipelines(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkComputePipelineCreateInfo *ci,
                              const VkAllocationCallbacks *a, VkPipeline *out);
// Around the library's dispatch; `count`: this frame is part of the means
void fsr_passes_begin(VkCommandBuffer cb, bool count);
void fsr_passes_end(void);
// The means since the last call in the log (`list`: one line a dispatch), and start again
void fsr_passes_report(const char *variant, bool list);
