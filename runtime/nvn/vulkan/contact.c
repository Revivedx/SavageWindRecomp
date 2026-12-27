// Sun contact shadows (Video > Advanced > Sun contact shadows; settings.h contact_shadows, percent strength, 0 off).
//
// BOTW lights its scene in deferred passes. The G-buffer pass draws 6 colour targets at the scene's size (the first
// RGBA8, the sixth the B10G11R11 light buffer the lighting is added up in) over a D32F depth. A pass at half that
// size with 6 targets, the sixth RGBA8, makes the sun shadow mask: its red is the sun's visibility, 1 in the sun and
// 0 in the cascades' shadow and under cover (rock overhead, shrines, caves). The composite then draws the lighting
// into the light buffer, its only target, over a depth of its size. Fog, water, effects, the sky and the
// post-processing follow.
//
// The cascades (896 texels across tens of metres) are too coarse for the shadow a foot, a stone or a strap casts
// where it touches. So at the first draw after the composite, a full-screen draw marches each sunlit pixel within
// 40 m 16 steps toward the sun through the scene's depth; where the ray passes a little behind something close, the
// pixel is in a contact shadow and its colour is multiplied down (blending dst * k: no copy of the colour and no
// storage usage on the game's targets, so turning it on and off needs no new images). What is drawn after the
// composite (water, effects, the sky) is left as it is. Only the sun mask's sunlit pixels are darkened, so the
// cascades' shadow, caves and the inside of shrines keep the game's ambient light and texture detail.
//
// Tuned for BOTW's grass, whose blades are drawn into the scene's depth: a blade (a pixel whose neighbours about
// 1.5 cm away on one screen axis both lie well behind it) is not darkened, a hit counts only when the ray stays behind
// what it passes for 8 cm and two steps at least (it passes behind a blade within a step or two; a limb, a stone or a
// wall takes longer; in the tall grass of the fields two steps alone, 3 cm near the camera, left strokes on the blades
// behind other blades), the depth window is 10 cm + 0.6 % of the distance, and a pixel loses at most 60 % of its
// colour: on bright grass and stone a black contact shadow reads as a stroke, not a shadow.
//
// The camera: the composite's fragment constant buffer c3 (0x920 bytes, the scene camera's block, with the vertex
// stage's rows): the projection's x and y scales in rows 7.x and 8.y, its depth terms in row 9.zw (clip z = A z + B,
// clip w = -z), near and far in row 14.xy, and in row 44.xyz the first sun cascade's depth axis in view space, whose
// negation points toward the sun. The shadow cascades bind a block of that size too, with a far plane of about 1400:
// only one past 10001 is the world camera's (as output_scale.c tells it).
//
// SAVAGEWIND_CONTACT_DEBUG (read once): 1 the shadow factor in grey, 2 the sun mask's visibility, 3 the distance the
// depth holds (white from 40 m), instead of the picture.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../settings.h"
#include "contact.h"
#include "exec/internal.h"
#include "record.h"

uint64_t renderer_present_count(void);

// push constants: cam (x scale, y scale, A, B), sun (direction toward it in view space, strength 0..1), size (w, h,
// 1/w, 1/h), opt (debug view, 1 with a mask, 1 when the depth holds (ndc + 1) / 2, 1 when row 0 is clip y -1)
static const char *k_contact_src =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D depth_tex;\n"
    "layout(set = 0, binding = 1) uniform sampler2D mask_tex;\n"
    "layout(push_constant) uniform PC { vec4 cam; vec4 sun; vec4 size; vec4 opt; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "ivec2 dim;\n"
    // (the distance in front of the camera the depth holds at q, from the projection's own depth terms)
    "float dist_at(ivec2 q) {\n"
    "  float d = texelFetch(depth_tex, clamp(q, ivec2(0), dim - 1), 0).r;\n"
    "  float ndc = pc.opt.z > 0.5 ? d * 2.0 - 1.0 : d;\n"
    "  return pc.cam.w / (ndc + pc.cam.z);\n"
    "}\n"
    "vec2 clip_y(vec2 c) { return pc.opt.w > 0.5 ? c : vec2(c.x, -c.y); }\n"
    "vec3 view_at(vec2 uv, float z) {\n"
    "  vec2 c = clip_y(uv * 2.0 - 1.0);\n"
    "  return vec3(c.x * z / pc.cam.x, c.y * z / pc.cam.y, -z);\n"
    "}\n"
    "vec2 uv_of(vec3 v) { return clip_y(vec2(v.x * pc.cam.x, v.y * pc.cam.y) / -v.z) * 0.5 + 0.5; }\n"
    "vec3 view_px(ivec2 q) {\n"
    "  q = clamp(q, ivec2(0), dim - 1);\n"
    "  return view_at((vec2(q) + 0.5) * pc.size.zw, dist_at(q));\n"
    "}\n"
    // (the surface's normal: on each axis the step to the neighbour on the same surface, the nearer one in distance,
    //  so an edge pixel doesn't take the step to what lies behind it. One pixel in from the border, where both
    //  neighbours exist. Turned toward the camera; zero where the depth gives no surface)
    "vec3 normal_at(ivec2 px) {\n"
    "  ivec2 c = clamp(px, ivec2(1), dim - 2);\n"
    "  vec3 p = view_px(c);\n"
    "  vec3 l = view_px(c - ivec2(1, 0)), r = view_px(c + ivec2(1, 0));\n"
    "  vec3 b = view_px(c - ivec2(0, 1)), t = view_px(c + ivec2(0, 1));\n"
    "  vec3 dx = abs(r.z - p.z) < abs(l.z - p.z) ? r - p : p - l;\n"
    "  vec3 dy = abs(t.z - p.z) < abs(b.z - p.z) ? t - p : p - b;\n"
    "  vec3 n = cross(dx, dy);\n"
    "  float n2 = dot(n, n);\n"
    "  if (!(n2 > 1e-24)) return vec3(0.0);\n"
    "  n *= inversesqrt(n2);\n"
    "  return dot(n, p) > 0.0 ? -n : n;\n"
    "}\n"
    // (a grass blade: on one screen axis both neighbours about 1.5 cm away lie well behind it, where a limb, a stone or
    //  the ground goes on at least on one side. A near blade is several pixels wide: up to 4 pixels out)
    "bool blade(ivec2 px, float z) {\n"
    "  int r = int(clamp(0.015 * pc.cam.y * pc.size.y / (2.0 * z), 1.0, 4.0));\n"
    "  float behind = z + 0.05 + z * 0.01;\n"
    "  return (dist_at(px - ivec2(r, 0)) > behind && dist_at(px + ivec2(r, 0)) > behind) ||\n"
    "         (dist_at(px - ivec2(0, r)) > behind && dist_at(px + ivec2(0, r)) > behind);\n"
    "}\n"
    "float ign(vec2 p) { return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }\n"
    // (how much of the colour to take away, 0 to 0.6)
    "float shade(ivec2 px, vec2 uv, float z, float sun) {\n"
    "  if (!(sun > 0.0) || !(z < 40.0)) return 0.0;\n"
    "  vec3 p = view_at(uv, z);\n"
    // (only direct sunlight is taken away: a face turned from the sun gets none, and the composite put its ambient
    //  light and fog there; a face at a grazing angle a share)
    "  float facing = smoothstep(0.0, 0.3, dot(normal_at(px), pc.sun.xyz));\n"
    "  if (facing <= 0.0 || blade(px, z)) return 0.0;\n"
    // (longer further out, where a pixel covers more ground: 0.24 m up to 4 m, 0.6 m from 10 m. It went on to 1.8 m at
    //  30 m: that far it found the sheets of leaves a tree is made of, which cross each other, and drew a dark stroke
    //  along each crossing, #1840)
    "  float step_len = 0.6 * clamp(z / 10.0, 0.4, 1.0) / 16.0;\n"
    "  float lo = 0.02 + z * 0.002, hi = 0.10 + z * 0.006;\n"
    // (a hit counts once the ray has stayed behind a surface for 8 cm, and two steps at least: the ray passes
    //  behind a grass blade, a few centimetres across, within a step or two, behind a limb, a stone or a wall for
    //  longer. Two steps alone are too few near the camera, where a step is 1.5 cm)
    "  int need = max(2, int(ceil(0.08 / step_len)));\n"
    "  float t = step_len * (0.25 + ign(vec2(px))), first = 0.0, hit = 0.0;\n"
    "  int run = 0;\n"
    "  for (int i = 0; i < 16; i++, t += step_len) {\n"
    "    vec3 q = p + pc.sun.xyz * t;\n"
    "    if (q.z > -0.05) break;\n"
    "    vec2 quv = uv_of(q);\n"
    "    if (any(lessThan(quv, vec2(0.0))) || any(greaterThan(quv, vec2(1.0)))) break;\n"
    "    float in_front = -q.z - dist_at(ivec2(quv * pc.size.xy));\n"
    "    if (in_front > lo && in_front < hi) {\n"
    "      if (run++ == 0) first = 1.0 - float(i) / 16.0;\n"  // (a hit near the pixel shadows more than one far off)
    "      if (run >= need) { hit = first; break; }\n"
    "    } else {\n"
    "      run = 0;\n"
    "    }\n"
    "  }\n"
    "  return min(pc.sun.w * hit * (1.0 - smoothstep(15.0, 40.0, z)) * facing * sun, 0.6);\n"
    "}\n"
    "void main() {\n"
    "  dim = ivec2(pc.size.xy);\n"
    "  ivec2 px = ivec2(gl_FragCoord.xy);\n"
    "  vec2 uv = (vec2(px) + 0.5) * pc.size.zw;\n"
    "  float sun = pc.opt.y > 0.5 ? textureLod(mask_tex, uv, 0.0).r : 1.0;\n"
    "  float z = dist_at(px);\n"
    "  int view = int(pc.opt.x + 0.5);\n"
    "  if (view == 2) { o = vec4(vec3(sun), 1.0); return; }\n"
    "  if (view == 3) { o = vec4(vec3(clamp(z / 40.0, 0.0, 1.0)), 1.0); return; }\n"
    "  float k = 1.0 - shade(px, uv, z, sun);\n"
    "  if (view == 1) { o = vec4(vec3(k), 1.0); return; }\n"
    "  if (k >= 0.999) discard;\n"
    "  o = vec4(k, k, k, 1.0);\n"
    "}\n";

// The world camera's far plane is beyond this; the shadow cascades' blocks have one of about 1400
#define WORLD_FAR 10001.0f

static struct {
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;      // the darkening (dst * k), or with a debug view the view itself
    VkFormat pipe_fmt;
    bool failed;
    int debug;
    // this frame's, found by the draws
    uint64_t gb_frame;           // the frame the G-buffer below was seen in
    NvnTexture *gb_depth_t, *scene_t, *mask_t, *mask_last;
    TexBackend *scene, *depth, *mask;
    int masks;                   // passes that looked like the mask this frame (the first one is taken)
    bool flip, dm1;
    bool pending;                // the composite was drawn: the march comes before whatever is drawn next
    bool done;                   // this frame's march is made: once a G-buffer
    float pc[16];
    bool logged, no_cam_logged, none_logged;
    uint64_t on_frame, ran;      // (the log: the frame the setting was seen on first, marches recorded)
} C;

RT_ON_RESET(contact_reset) {
    C.gb_frame = 0;
    C.gb_depth_t = C.scene_t = C.mask_t = C.mask_last = NULL;
    C.scene = C.depth = C.mask = NULL;
    C.pending = C.done = false;
}

static bool make_pipeline(VkFormat fmt) {
    if (C.pipe && C.pipe_fmt == fmt) return true;
    if (C.failed) return false;
    if (!C.layout) {
        C.debug = getenv("SAVAGEWIND_CONTACT_DEBUG") ? atoi(getenv("SAVAGEWIND_CONTACT_DEBUG")) : 0;
        VkDescriptorSetLayoutBinding b[2] = {
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b};
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof C.pc};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &C.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        if (vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &C.dsl) != VK_SUCCESS ||
            vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &C.layout) != VK_SUCCESS) {
            LOG("[contact] off: its pipeline layout could not be made\n");
            C.failed = true;
            return false;
        }
    }
    VkShaderModule fs = vk_compile_glsl(k_contact_src, STAGE_FRAGMENT, "contact");
    if (!fs) {
        LOG("[contact] off: its shader did not compile\n");
        C.failed = true;
        return false;
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    // (the light buffer times k; a debug view replaces it)
    VkPipelineColorBlendAttachmentState cba = {.blendEnable = !C.debug, .srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR,
                                               .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO, .colorBlendOp = VK_BLEND_OP_ADD,
                                               .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
                                               .alphaBlendOp = VK_BLEND_OP_ADD,
                                               .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = C.layout};
    VkPipeline p;
    VkResult r = vk_create_graphics_pipelines(g_vk.pcache, 1, &pi, &p);
    vkDestroyShaderModule(g_vk.dev, fs, NULL);
    if (r != VK_SUCCESS) {
        LOG("[contact] off: its pipeline could not be made (%d)\n", r);
        C.failed = true;
        return false;
    }
    // (a light buffer of another format, never seen in BOTW: the old pipeline may still be in a submission)
    if (C.pipe) LOG("[contact] the light buffer's format changed (%#x to %#x): a second pipeline\n", C.pipe_fmt, fmt);
    C.pipe = p, C.pipe_fmt = fmt;
    return true;
}

static TexBackend *target(NvnTexture *t) { return t && t->backend ? vk_tex(t, true) : NULL; }

static void march(void) {
    C.pending = false;
    C.done = true;
    // (looked up now: a backend kept since the G-buffer was seen may have been remade)
    TexBackend *sb = target(C.scene_t), *db = target(C.gb_depth_t), *mb = target(C.mask_t);
    if (!sb || !db || !sb->image || !db->image || !make_pipeline(sb->format)) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    static const VkComponentMapping id = {0};
    VkImageView out = vk_image_view(sb, VK_IMAGE_VIEW_TYPE_2D, sb->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView dv = vk_image_view(db, VK_IMAGE_VIEW_TYPE_2D, db->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView mv = mb && mb->image ? vk_image_view(mb, VK_IMAGE_VIEW_TYPE_2D, mb->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT)
                                     : VK_NULL_HANDLE;
    if (!out || !dv) return;
    C.pc[12] = (float)C.debug;
    C.pc[13] = mv ? 1.0f : 0.0f;
    C.pc[14] = C.dm1 ? 1.0f : 0.0f;
    C.pc[15] = C.flip ? 1.0f : 0.0f;
    C.pc[8] = (float)sb->width, C.pc[9] = (float)sb->height, C.pc[10] = 1.0f / sb->width, C.pc[11] = 1.0f / sb->height;
    if (!C.logged) {
        C.logged = true;
        const float *p = C.pc;
        LOG("[contact] sun contact shadows at %d%%%s: scene %ux%u (light buffer format %#x), depth %ux%u format %#x, sun mask %s",
            g_settings.contact_shadows, C.debug ? " (debug view)" : "", sb->width, sb->height, sb->format, db->width,
            db->height, db->format, mv ? "" : "none: every pixel counts as sunlit");
        if (mv) LOG("%ux%u format %#x (%d such passes, the first taken)", mb->width, mb->height, mb->format, C.masks);
        LOG(", sun toward %.3f %.3f %.3f (view space), near %g far %g (projection: %g %g), depth %s, rows %s\n", p[4], p[5], p[6],
            p[2] != 1 ? p[3] / (p[2] - 1) : 0.0, p[2] != -1 ? p[3] / (p[2] + 1) : 0.0, p[0], p[1], C.dm1 ? "(ndc + 1) / 2" : "ndc",
            C.flip ? "from clip y -1" : "from clip y +1");
    }
    vk_full_barrier(cb);
    gp_mark(cb, "contact shadows %ux%u", sb->width, sb->height);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = out,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {sb->width, sb->height}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkDescriptorSet set = vk_alloc_set(C.dsl);
    VkSampler smp = vk_default_sampler(false);
    VkDescriptorImageInfo ii[2] = {{smp, dv, VK_IMAGE_LAYOUT_GENERAL}, {smp, mv ? mv : dv, VK_IMAGE_LAYOUT_GENERAL}};  // (no mask: not read)
    VkWriteDescriptorSet w[2];
    for (uint32_t i = 0; i < 2; i++)
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    rec_UpdateDescriptorSets(2, w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, C.pipe);
    vk_dyn_forget();
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, C.layout, 0, 1, &set, 0, NULL);
    VkViewport vp = {0, 0, (float)sb->width, (float)sb->height, 0, 1};
    VkRect2D sc = {{0, 0}, {sb->width, sb->height}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    rec_CmdPushConstants(cb, C.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof C.pc, C.pc);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_full_barrier(cb);
    snap_reason = "contact shadows";
    snapshots_invalidate(C.scene_t);  // (a snapshot of the light buffer taken before is stale)
    st.rt_dirty = true;               // (the game's pass begins again)
    C.ran++;
}

static bool half_of(uint32_t half, uint32_t full) { return half * 2 + 2 >= full && half * 2 <= full + 2; }

void contact_draw(bool flip_y, bool depth_minus_one) {
    if (g_settings.contact_shadows <= 0) {
        C.pending = false;
        C.on_frame = 0;
        return;
    }
    uint64_t frame = renderer_present_count();
    if (!C.on_frame) C.on_frame = frame + 1;
    int n = 0;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) n += st.rt.color[i] != NULL;
    NvnTexture *d = st.rt.depth, *c0 = st.rt.ncolor ? st.rt.color[0] : NULL;
    // the composite: the light buffer alone, over a depth of its size (several draws, one a class of material)
    // (this frame's G-buffer only)
    bool comp = C.scene && C.gb_frame == frame && n == 1 && c0 && d && (c0 == C.scene_t || target(c0) == C.scene);
    if (comp) {
        TexBackend *db = target(d);
        comp = db && db->width == C.scene->width && db->height == C.scene->height;
    }
    if (C.pending && !comp) march();
    // (the first run of composite draws is the lighting. Later ones into the same buffer, over its depth and with the
    // same camera are fog and effects: up to six more a frame in Hateno, and a march after each multiplied the shadow
    // down to black, #1840)
    if (comp && C.done) return;
    if (comp && !C.pending) {
        Range u = st.ubuf[1][0];
        const float *f = (const float *)(uintptr_t)u.addr;
        if (u.addr && u.size >= 0x920 && f[14 * 4 + 1] > WORLD_FAR && f[7 * 4] > 0 && f[8 * 4 + 1] > 0) {
            float lx = -f[44 * 4], ly = -f[44 * 4 + 1], lz = -f[44 * 4 + 2], ll = sqrtf(lx * lx + ly * ly + lz * lz);
            if (ll > 1e-6f) {
                float pc[8] = {f[7 * 4], f[8 * 4 + 1], f[9 * 4 + 2], f[9 * 4 + 3], lx / ll, ly / ll, lz / ll,
                               (float)(g_settings.contact_shadows > 100 ? 100 : g_settings.contact_shadows) / 100.0f};
                memcpy(C.pc, pc, sizeof pc);
                C.pending = true;
            }
        } else if (!C.no_cam_logged) {
            C.no_cam_logged = true;
            LOG("[contact] a lighting composite without the world camera's block (c3 at %#llx, %#llx bytes): skipped there\n",
                (unsigned long long)u.addr, (unsigned long long)u.size);
        }
        return;
    }
    if (!C.ran && C.on_frame && frame > C.on_frame + 600 && !C.none_logged) {
        C.none_logged = true;  // (once)
        LOG("[contact] no G-buffer and lighting composite found in 600 frames: no contact shadows yet\n");
    }
    if (!d || n < 6 || st.rt.ncolor < 6) return;
    NvnTexture *c5 = st.rt.color[5];
    // the G-buffer (many draws: once a frame is enough), then the sun shadow mask
    if (C.gb_frame == frame && (c5 == C.mask_t || (d == C.gb_depth_t && c5 == C.scene_t))) return;
    TexBackend *db = target(d), *sb = target(c5), *ab = target(c0);
    if (!db || !sb || !ab) return;
    if (vk_texture_scale_group(d) == RS_SCENE && (db->format == VK_FORMAT_D32_SFLOAT || db->format == VK_FORMAT_D32_SFLOAT_S8_UINT) &&
        sb->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && sb->width == db->width && sb->height == db->height && sb->samples == 1 &&
        (ab->format == VK_FORMAT_R8G8B8A8_UNORM || ab->format == VK_FORMAT_R8G8B8A8_SRGB)) {
        C.gb_frame = frame;
        C.gb_depth_t = d, C.scene_t = c5, C.mask_t = C.mask_last = NULL;
        C.scene = sb, C.depth = db, C.mask = NULL, C.masks = 0;
        C.flip = flip_y, C.dm1 = depth_minus_one;
        C.pending = C.done = false;
        return;
    }
    // the mask: after the G-buffer, 6 targets at half the scene's size (rounded either way), the sixth RGBA8; the
    // first such pass of the frame
    if (n != 6 || C.gb_frame != frame || !C.scene || !sb->image || sb->samples != 1 ||
        (sb->format != VK_FORMAT_R8G8B8A8_UNORM && sb->format != VK_FORMAT_R8G8B8A8_SRGB) || !half_of(sb->width, C.scene->width) ||
        !half_of(sb->height, C.scene->height))
        return;
    if (c5 != C.mask_last) C.masks++, C.mask_last = c5;
    if (!C.mask) C.mask_t = c5, C.mask = sb;
}

void contact_flush(void) {
    if (C.pending) march();
}
