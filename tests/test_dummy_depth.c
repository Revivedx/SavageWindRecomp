// runtime/nvn/vulkan/dummy_depth.h: what Intel's legacy driver does with the targets of the passes, as read out of its
// crashes (#1554), over the passes of a new game's and a saved one's first seconds: with the dummy depth target none of
// them reads an attachment no pass filled in, and the pipelines' formats are those of the passes they are drawn in.
#include <stdio.h>
#include <string.h>
#include "nvn/vulkan/dummy_depth.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

typedef struct { bool has_depth; VkImageView at[9]; } Driver;
#define VIEW(n) ((VkImageView)(uintptr_t)(n))

// vkCmdBeginRendering there; false: it reads 0x298
static bool driver_begin(Driver *d, const VkRenderingInfo *ri) {
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) d->at[i] = ri->pColorAttachments[i].imageView;
    const VkRenderingAttachmentInfo *z = ri->pDepthAttachment ? ri->pDepthAttachment : ri->pStencilAttachment;
    if (z) d->has_depth = true, d->at[ri->colorAttachmentCount] = z->imageView;
    return !d->has_depth || d->at[ri->colorAttachmentCount];
}

static bool play(const int (*pass)[2], int n, bool fix) {  // {color targets, depth}
    Driver d = {0};
    VkRenderingAttachmentInfo ca[8], z = {.imageView = VIEW(100)}, dummy;
    for (int i = 0; i < 8; i++) ca[i] = (VkRenderingAttachmentInfo){.imageView = VIEW(1 + i)};
    for (int i = 0; i < n; i++) {
        VkRenderingInfo ri = {.colorAttachmentCount = (uint32_t)pass[i][0], .pColorAttachments = ca,
                              .pDepthAttachment = pass[i][1] ? &z : NULL};
        if (fix && dummy_depth_pass(&ri)) dummy = dummy_depth_attachment(VIEW(200)), ri.pDepthAttachment = &dummy;
        if (!driver_begin(&d, &ri)) return false;
    }
    return true;
}

static VkFormat pipeline_depth(uint32_t ncolor, VkFormat depth, VkFormat stencil) {
    VkPipelineRenderingCreateInfo r = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = ncolor,
                                       .depthAttachmentFormat = depth, .stencilAttachmentFormat = stencil};
    VkPipelineCreationFeedbackCreateInfo fb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pNext = &r};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &fb};
    dummy_depth_pipeline(&pi);
    return r.depthAttachmentFormat;
}

int main(void) {
    const uint32_t legacy = VK_MAKE_API_VERSION(0, 1, 3, 215), newer = VK_MAKE_API_VERSION(0, 1, 3, 275);
    CHECK(dummy_depth_wanted(VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, legacy, NULL));
    CHECK(dummy_depth_wanted(VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, legacy, ""));
    CHECK(!dummy_depth_wanted(VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, newer, NULL));
    CHECK(!dummy_depth_wanted(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, legacy, NULL));
    CHECK(!dummy_depth_wanted(VK_DRIVER_ID_NVIDIA_PROPRIETARY, legacy, NULL));
    CHECK(dummy_depth_wanted(VK_DRIVER_ID_NVIDIA_PROPRIETARY, newer, "1"));
    CHECK(!dummy_depth_wanted(VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, legacy, "0"));

    // one color target, depth only, one color target: the crash; with more targets before, not
    static const int new_game[][2] = {{1, 0}, {0, 1}, {0, 1}, {1, 0}}, saved[][2] = {{1, 0}, {8, 0}, {0, 1}, {0, 1}, {1, 0}};
    static const int wider[][2] = {{1, 1}, {1, 0}, {2, 0}};
    CHECK(!play(new_game, 4, false));
    CHECK(play(saved, 5, false));
    CHECK(!play(wider, 3, false));
    CHECK(play(new_game, 4, true));
    CHECK(play(saved, 5, true));
    CHECK(play(wider, 3, true));

    CHECK(pipeline_depth(1, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED) == DUMMY_DEPTH_FORMAT);
    CHECK(pipeline_depth(1, VK_FORMAT_D16_UNORM, VK_FORMAT_UNDEFINED) == VK_FORMAT_D16_UNORM);
    CHECK(pipeline_depth(1, VK_FORMAT_UNDEFINED, VK_FORMAT_S8_UINT) == VK_FORMAT_UNDEFINED);
    CHECK(pipeline_depth(0, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED) == VK_FORMAT_UNDEFINED);  // (a library's state, no targets)
    if (fails) return 1;
    printf("dummy depth: ok\n");
    return 0;
}
