// Intel's legacy Windows driver (6th to 10th generation graphics, 31.0.101.21xx, API 1.3.215, its last one) marks its
// render state as having depth at a pass with a depth or stencil target, and nothing clears the mark. A later pass
// without one then reads the attachment after its last color target, which is empty until some pass had that many
// targets: igvk64.dll+5cfab2 reading 0x298 in vkCmdBeginRendering (#1554, #622, #596, #332). In a new game that is the
// terrain's 192x192 pass: the run's first two passes with depth come right before it, with no pass of two targets yet.
// A saved game has drawn passes of eight targets by then, and gets past. So there every pass with color targets and no
// depth gets a dummy depth target, and the pipelines drawn in those passes its format (device.c, g_vk.dummy_depth).
// tests/test_dummy_depth.c.
#pragma once
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define DUMMY_DEPTH_FORMAT VK_FORMAT_D32_SFLOAT

// force: SAVAGEWIND_VK_DUMMY_DEPTH (0 / 1; NULL or empty: by the driver)
static inline bool dummy_depth_wanted(VkDriverId driver, uint32_t api, const char *force) {
    if (force && *force) return atoi(force) != 0;
    return driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS && api < VK_MAKE_API_VERSION(0, 1, 3, 216);
}

static inline bool dummy_depth_pass(const VkRenderingInfo *ri) {
    return ri->colorAttachmentCount && !ri->pDepthAttachment && !ri->pStencilAttachment;
}

// (nothing is kept in it or read from it: the depth test is off in these passes, as without a target)
static inline VkRenderingAttachmentInfo dummy_depth_attachment(VkImageView view) {
    VkRenderingAttachmentInfo at;  // (imgui_glue.cpp includes this too)
    memset(&at, 0, sizeof at);
    at.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    at.imageView = view;
    at.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    at.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    return at;
}

// The rendering info chained to a pipeline about to be made for such a pass (the caller's own, not a constant)
static inline void dummy_depth_pipeline(const VkGraphicsPipelineCreateInfo *pi) {
    for (VkBaseOutStructure *s = (VkBaseOutStructure *)pi->pNext; s; s = s->pNext) {
        if (s->sType != VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) continue;
        VkPipelineRenderingCreateInfo *r = (VkPipelineRenderingCreateInfo *)s;
        if (r->colorAttachmentCount && !r->depthAttachmentFormat && !r->stencilAttachmentFormat)
            r->depthAttachmentFormat = DUMMY_DEPTH_FORMAT;
    }
}
