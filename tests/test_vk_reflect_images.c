// Compile a mixed descriptor set and check the layout types without a GPU or game files.
#include "../runtime/nvn/vulkan/shaders.h"
#include <shaderc/shaderc.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    const char *src =
        "#version 450\n"
        "layout(local_size_x=1) in;\n"
        "layout(set=1,binding=0,r32ui) uniform uimage2D dst[2];\n"
        "layout(set=1,binding=1) uniform texture2D src;\n"
        "layout(set=1,binding=2) uniform sampler samp;\n"
        "layout(set=1,binding=3) uniform sampler2D combined;\n"
        "layout(set=1,binding=4,r32ui) readonly uniform uimage2D inputImage;\n"
        "void main() {\n"
        "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
        "  vec4 a = texelFetch(sampler2D(src,samp),p,0) + texelFetch(combined,p,0);\n"
        "  imageStore(dst[1],p,uvec4(a)+imageLoad(inputImage,p));\n"
        "}\n";
    const VkDescriptorType expected[] = {
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLER,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
    };
    shaderc_compiler_t cc = shaderc_compiler_initialize();
    if (!cc) return 1;
    shaderc_compilation_result_t result = shaderc_compile_into_spv(cc, src, strlen(src), shaderc_compute_shader,
                                                                  "mixed-images", "main", NULL);
    shaderc_compiler_release(cc);
    if (!result) return 1;
    if (shaderc_result_get_compilation_status(result) != shaderc_compilation_status_success) {
        fprintf(stderr, "%s\n", shaderc_result_get_error_message(result));
        shaderc_result_release(result);
        return 1;
    }
    VkBindingInfo bindings[6];
    int count = vk_reflect((const uint32_t *)shaderc_result_get_bytes(result),
                           shaderc_result_get_length(result) / 4, bindings, 6);
    shaderc_result_release(result);
    unsigned seen = 0;
    for (int i = 0; i < count; i++) {
        VkBindingInfo b = bindings[i];
        if (b.set != 1 || b.binding >= 5 || b.type != expected[b.binding]) {
            fprintf(stderr, "unexpected set %u binding %u type %d\n", b.set, b.binding, b.type);
            return 1;
        }
        seen |= 1u << b.binding;
    }
    return count != 5 || seen != 31;
}
