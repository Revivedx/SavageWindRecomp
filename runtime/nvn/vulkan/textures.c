// Vulkan textures: NVN formats, images, change-detected uploads from guest memory, views and samplers
// (counterpart of the texture half of metal.m and the view helpers of renderer.m).
#ifdef _WIN32
#include <windows.h>
#endif
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <stdarg.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "../../benchopt.h"
#include "vk.h"
#include "tex_async.h"
#include "vram.h"
#include "../../prof.h"
#include "record.h"
#include "shaders.h"
#include "../../settings.h"
#include "../astc.h"
#include "../../perfcount.h"
#include "../glyphs.h"
#include "../hw_illust.h"
#include "../renderer.h"
#include "../../platform.h"
#include "../text_redraw.h"
#include "../text_upscale.h"

#ifdef __linux__
#define TT_HERE 1  // (opt tex_track acts on this platform: textrack.c; elsewhere its check always says TT_SAMPLE)
#else
#define TT_HERE 0
#endif

// ================================================================== formats
typedef struct { VkFormat vf; uint8_t expand_rgb, alpha_one; } VkFmt;

static VkFmt fmt_of(uint32_t f) {
    switch (f) {
    case 0x01: return (VkFmt){VK_FORMAT_R8_UNORM};
    case 0x02: return (VkFmt){VK_FORMAT_R8_SNORM};
    case 0x03: return (VkFmt){VK_FORMAT_R8_UINT};
    case 0x04: return (VkFmt){VK_FORMAT_R8_SINT};
    case 0x05: return (VkFmt){VK_FORMAT_R16_SFLOAT};
    case 0x06: return (VkFmt){VK_FORMAT_R16_UNORM};
    case 0x07: return (VkFmt){VK_FORMAT_R16_SNORM};
    case 0x08: return (VkFmt){VK_FORMAT_R16_UINT};
    case 0x09: return (VkFmt){VK_FORMAT_R16_SINT};
    case 0x0A: return (VkFmt){VK_FORMAT_R32_SFLOAT};
    case 0x0B: return (VkFmt){VK_FORMAT_R32_UINT};
    case 0x0C: return (VkFmt){VK_FORMAT_R32_SINT};
    case 0x0D: return (VkFmt){VK_FORMAT_R8G8_UNORM};
    case 0x0E: return (VkFmt){VK_FORMAT_R8G8_SNORM};
    case 0x0F: return (VkFmt){VK_FORMAT_R8G8_UINT};
    case 0x10: return (VkFmt){VK_FORMAT_R8G8_SINT};
    case 0x11: return (VkFmt){VK_FORMAT_R16G16_SFLOAT};
    case 0x12: return (VkFmt){VK_FORMAT_R16G16_UNORM};
    case 0x13: return (VkFmt){VK_FORMAT_R16G16_SNORM};
    case 0x14: return (VkFmt){VK_FORMAT_R16G16_UINT};
    case 0x15: return (VkFmt){VK_FORMAT_R16G16_SINT};
    case 0x16: return (VkFmt){VK_FORMAT_R32G32_SFLOAT};
    case 0x17: return (VkFmt){VK_FORMAT_R32G32_UINT};
    case 0x18: return (VkFmt){VK_FORMAT_R32G32_SINT};
    case 0x19: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM, 1, 1};  // RGB8: expanded on upload
    case 0x25: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM};
    case 0x26: return (VkFmt){VK_FORMAT_R8G8B8A8_SNORM};
    case 0x27: return (VkFmt){VK_FORMAT_R8G8B8A8_UINT};
    case 0x28: return (VkFmt){VK_FORMAT_R8G8B8A8_SINT};
    case 0x29: return (VkFmt){VK_FORMAT_R16G16B16A16_SFLOAT};
    case 0x2A: return (VkFmt){VK_FORMAT_R16G16B16A16_UNORM};
    case 0x2B: return (VkFmt){VK_FORMAT_R16G16B16A16_SNORM};
    case 0x2C: return (VkFmt){VK_FORMAT_R16G16B16A16_UINT};
    case 0x2D: return (VkFmt){VK_FORMAT_R16G16B16A16_SINT};
    case 0x2E: return (VkFmt){VK_FORMAT_R32G32B32A32_SFLOAT};
    case 0x2F: return (VkFmt){VK_FORMAT_R32G32B32A32_UINT};
    case 0x30: return (VkFmt){VK_FORMAT_R32G32B32A32_SINT};
    case 0x31: return (VkFmt){VK_FORMAT_S8_UINT};
    case 0x32: return (VkFmt){VK_FORMAT_D16_UNORM};
    case 0x33: return (VkFmt){VK_FORMAT_D32_SFLOAT};  // DEPTH24 (as on Metal: no 24-bit depth there)
    case 0x34: return (VkFmt){VK_FORMAT_D32_SFLOAT};
    case 0x35: return (VkFmt){VK_FORMAT_D32_SFLOAT_S8_UINT};
    case 0x36: return (VkFmt){VK_FORMAT_D32_SFLOAT_S8_UINT};
    case 0x37: return (VkFmt){VK_FORMAT_R8G8B8A8_SRGB, 0, 1};
    case 0x38: return (VkFmt){VK_FORMAT_R8G8B8A8_SRGB};
    case 0x39: return (VkFmt){VK_FORMAT_R4G4B4A4_UNORM_PACK16};   // Metal ABGR4Unorm
    case 0x3A: return (VkFmt){VK_FORMAT_R5G6B5_UNORM_PACK16};     // Metal B5G6R5Unorm
    case 0x3B: return (VkFmt){VK_FORMAT_R5G5B5A1_UNORM_PACK16};   // Metal A1BGR5Unorm
    case 0x3C: return (VkFmt){VK_FORMAT_R5G6B5_UNORM_PACK16};
    case 0x3D: return (VkFmt){VK_FORMAT_A2B10G10R10_UNORM_PACK32};
    case 0x3E: return (VkFmt){VK_FORMAT_A2B10G10R10_UINT_PACK32};
    case 0x3F: return (VkFmt){VK_FORMAT_B10G11R11_UFLOAT_PACK32};
    case 0x40: return (VkFmt){VK_FORMAT_E5B9G9R9_UFLOAT_PACK32};
    case 0x41: case 0x42: return (VkFmt){VK_FORMAT_BC1_RGBA_UNORM_BLOCK};
    case 0x43: return (VkFmt){VK_FORMAT_BC2_UNORM_BLOCK};
    case 0x44: return (VkFmt){VK_FORMAT_BC3_UNORM_BLOCK};
    case 0x45: case 0x46: return (VkFmt){VK_FORMAT_BC1_RGBA_SRGB_BLOCK};
    case 0x47: return (VkFmt){VK_FORMAT_BC2_SRGB_BLOCK};
    case 0x48: return (VkFmt){VK_FORMAT_BC3_SRGB_BLOCK};
    case 0x49: return (VkFmt){VK_FORMAT_BC4_UNORM_BLOCK};
    case 0x4A: return (VkFmt){VK_FORMAT_BC4_SNORM_BLOCK};
    case 0x4B: return (VkFmt){VK_FORMAT_BC5_UNORM_BLOCK};
    // 0x4C = signed RGTC2; SAVAGEWIND_BC5_UNORM=1 decodes it unsigned (see metal.m / notes/PLAN.md)
    case 0x4C: {
        static int unorm = -1;
        if (unorm < 0) unorm = getenv("SAVAGEWIND_BC5_UNORM") != NULL;
        return (VkFmt){unorm ? VK_FORMAT_BC5_UNORM_BLOCK : VK_FORMAT_BC5_SNORM_BLOCK};
    }
    case 0x4D: return (VkFmt){VK_FORMAT_BC7_UNORM_BLOCK};
    case 0x4E: return (VkFmt){VK_FORMAT_BC7_SRGB_BLOCK};
    case 0x4F: return (VkFmt){VK_FORMAT_BC6H_SFLOAT_BLOCK};
    case 0x50: return (VkFmt){VK_FORMAT_BC6H_UFLOAT_BLOCK};
    case 0x6D: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM, 0, 1};
    case 0x71: return (VkFmt){VK_FORMAT_R16G16B16A16_SFLOAT, 0, 1};
    case 0x76: return (VkFmt){VK_FORMAT_R32G32B32A32_SFLOAT, 0, 1};
    case 0x79: return (VkFmt){VK_FORMAT_ASTC_4x4_UNORM_BLOCK};
    case 0x7A: return (VkFmt){VK_FORMAT_ASTC_5x4_UNORM_BLOCK};
    case 0x7B: return (VkFmt){VK_FORMAT_ASTC_5x5_UNORM_BLOCK};
    case 0x7C: return (VkFmt){VK_FORMAT_ASTC_6x5_UNORM_BLOCK};
    case 0x7D: return (VkFmt){VK_FORMAT_ASTC_6x6_UNORM_BLOCK};
    case 0x7E: return (VkFmt){VK_FORMAT_ASTC_8x5_UNORM_BLOCK};
    case 0x7F: return (VkFmt){VK_FORMAT_ASTC_8x6_UNORM_BLOCK};
    case 0x80: return (VkFmt){VK_FORMAT_ASTC_8x8_UNORM_BLOCK};
    case 0x81: return (VkFmt){VK_FORMAT_ASTC_10x5_UNORM_BLOCK};
    case 0x82: return (VkFmt){VK_FORMAT_ASTC_10x6_UNORM_BLOCK};
    case 0x83: return (VkFmt){VK_FORMAT_ASTC_10x8_UNORM_BLOCK};
    case 0x84: return (VkFmt){VK_FORMAT_ASTC_10x10_UNORM_BLOCK};
    case 0x85: return (VkFmt){VK_FORMAT_ASTC_12x10_UNORM_BLOCK};
    case 0x86: return (VkFmt){VK_FORMAT_ASTC_12x12_UNORM_BLOCK};
    case 0x87: return (VkFmt){VK_FORMAT_ASTC_4x4_SRGB_BLOCK};
    case 0x88: return (VkFmt){VK_FORMAT_ASTC_5x4_SRGB_BLOCK};
    case 0x89: return (VkFmt){VK_FORMAT_ASTC_5x5_SRGB_BLOCK};
    case 0x8A: return (VkFmt){VK_FORMAT_ASTC_6x5_SRGB_BLOCK};
    case 0x8B: return (VkFmt){VK_FORMAT_ASTC_6x6_SRGB_BLOCK};
    case 0x8C: return (VkFmt){VK_FORMAT_ASTC_8x5_SRGB_BLOCK};
    case 0x8D: return (VkFmt){VK_FORMAT_ASTC_8x6_SRGB_BLOCK};
    case 0x8E: return (VkFmt){VK_FORMAT_ASTC_8x8_SRGB_BLOCK};
    case 0x8F: return (VkFmt){VK_FORMAT_ASTC_10x5_SRGB_BLOCK};
    case 0x90: return (VkFmt){VK_FORMAT_ASTC_10x6_SRGB_BLOCK};
    case 0x91: return (VkFmt){VK_FORMAT_ASTC_10x8_SRGB_BLOCK};
    case 0x92: return (VkFmt){VK_FORMAT_ASTC_10x10_SRGB_BLOCK};
    case 0x93: return (VkFmt){VK_FORMAT_ASTC_12x10_SRGB_BLOCK};
    case 0x94: return (VkFmt){VK_FORMAT_ASTC_12x12_SRGB_BLOCK};
    case 0x95: case 0x96: case 0x97: return (VkFmt){VK_FORMAT_R5G5B5A1_UNORM_PACK16};
    case 0x98: return (VkFmt){VK_FORMAT_B8G8R8A8_UNORM, 0, 1};
    case 0x99: return (VkFmt){VK_FORMAT_B8G8R8A8_UNORM};
    case 0x9A: return (VkFmt){VK_FORMAT_B8G8R8A8_SRGB, 0, 1};
    case 0x9B: return (VkFmt){VK_FORMAT_B8G8R8A8_SRGB};
    default: return (VkFmt){VK_FORMAT_R8G8B8A8_UNORM};
    }
}

bool renderer_format_is_depth(uint32_t f) { return f >= 0x31 && f <= 0x36; }
bool renderer_format_has_stencil(uint32_t f) { return f == 0x31 || f == 0x35 || f == 0x36; }
VkFormat vk_format(uint32_t f) { return fmt_of(f).vf; }
bool vk_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }
bool renderer_format_alpha_one(uint32_t f) { return fmt_of(f).alpha_one; }

static VkImageAspectFlags aspect_of(uint32_t f) {
    if (f == 0x31) return VK_IMAGE_ASPECT_STENCIL_BIT;
    if (f == 0x35 || f == 0x36) return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (renderer_format_is_depth(f)) return VK_IMAGE_ASPECT_DEPTH_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

static bool format_supports(VkFormat f, VkFormatFeatureFlags want) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
    return (p.optimalTilingFeatures & want) == want;
}

// SAVAGEWIND_VK_ASTC_CPU=1: ASTC textures decoded on the CPU even where the driver samples them itself, to tell a
// driver's ASTC decoding apart from ours when a surface has wrong colours on one graphics card (#1066, Intel Iris Xe)
static bool astc_cpu_forced(void) {
    static int on = -1;
    if (on < 0) {
        on = getenv("SAVAGEWIND_VK_ASTC_CPU") != NULL;
        if (on) LOG("[vk] ASTC textures decoded on the CPU (SAVAGEWIND_VK_ASTC_CPU)\n");
    }
    return on;
}

static bool format_is_float(VkFormat f) {  // (uncompressed: these can hold NaN and Inf)
    switch (f) {
    case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R16G16B16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_R32G32B32_SFLOAT: case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        return true;
    default:
        return false;
    }
}

// ================================================================== output resolution / per-frame clears
// Render targets are allocated at one of two scales (runtime/nvn/output_scale.c sets both every presented frame):
//   RS_OUT    the game's final image (1920x1080, its halves) and the display images: the window's resolution, so the
//             HUD and menus are drawn sharp at any window size
//   RS_SCENE  the 3D scene's targets (1600x900 docked, and their fractions): the internal resolution, the window's
//             with the upscaler off, smaller by the upscaler's factor with it on (exec.c upscales at the composite)
//   RS_SHADOW shadow maps (BOTW's sun cascades: D16 896x896x3): Video > Shadow resolution, a width (448 for Potato,
//             2048 to 8192) they are made at instead of the game's (output_scale.c shadow_map_size). Also
//             their half-size copy (R16 448x448x3, the max of each 2x2), at the same factor: water and the other
//             forward-shaded surfaces take their shadows from it (issue #101)
//   RS_MAP    AppMap's terrain capture (2250x1080: its 1500x720 layout at 1.5x, exec.c map_capture_patch): RS_OUT's
//             vertical scale on both axes. At its guest size it held one map texel per 1080p pixel, so at 4K the map
//             was the 1080p picture stretched 2x. Also the HUD minimap's capture (288x288: its 192x192 pane at 1.5x,
//             drawn from the map tiles and put through the round mask onto the HUD), for the same reason. With Sharper
//             text, also the layouts' own RGBA8 captures of a pane (tex_scale_group, #1316)
static float g_rs[4][2] = {{1, 1}, {1, 1}, {1, 1}, {1, 1}};
static uint32_t g_shadow_size;
void renderer_get_scale(float *sx, float *sy) { *sx = g_rs[RS_OUT][0]; *sy = g_rs[RS_OUT][1]; }
void renderer_set_scale(float sx, float sy) { g_rs[RS_OUT][0] = sx; g_rs[RS_OUT][1] = sy; }
void renderer_get_scene_scale(float *sx, float *sy) { *sx = g_rs[RS_SCENE][0]; *sy = g_rs[RS_SCENE][1]; }
void renderer_set_scene_scale(float sx, float sy) { g_rs[RS_SCENE][0] = sx; g_rs[RS_SCENE][1] = sy; }
void renderer_set_shadow_size(uint32_t n) {  // (never past what the GPU can make: Extreme is 8192)
    g_shadow_size = n < g_vk.props.limits.maxImageDimension2D ? n : g_vk.props.limits.maxImageDimension2D;
}
uint64_t renderer_present_count(void);
static float rs_want(const TexBackend *b, int axis) {  // the scale a texture of b's group is wanted at now
    if (b->rs_group == RS_MAP) return g_rs[RS_OUT][1];
    if (b->rs_group != RS_SHADOW) return g_rs[b->rs_group][axis];
    // (square) bigger than the game's (High and up), or smaller (Potato); 0: the game's own
    return b->guest_w && g_shadow_size && g_shadow_size != b->guest_w ? (float)g_shadow_size / (float)b->guest_w : 1.0f;
}
// Accessibility > Outlines marks the things' pixels in the scene depth's stencil, and BOTW's scene depth has none (nvn
// 0x33 / 0x34): while the option is on, single-layer 2D depth images are made with one (all of them, since the game
// copies depth between them and a copy needs one format). Off: none, as the game has it. Read once a frame.
static bool wants_stencil(const NvnTexture *t) {
    static uint64_t at = ~0ull;
    static bool on;
    if (at != renderer_present_count()) at = renderer_present_count(), on = g_settings.outline_enemies || g_settings.outline_items;
    return on && (t->format == 0x33 || t->format == 0x34) && t->samples <= 1 && t->target == 1;
}
// DLSS Frame Generation wants the HUD's opacity in the final image's alpha (vk_fg_alpha_wanted): asked once a frame, so
// the image isn't made again halfway through one.
static bool fg_alpha_now(void) {
    static uint64_t at = ~0ull;
    static bool want;
    if (at != renderer_present_count()) at = renderer_present_count(), want = vk_fg_alpha_wanted();
    return want;
}
static bool rs_stale(const NvnTexture *t, const TexBackend *b) {
    // (chosen in play: the final image was made 10-bit, with no room for it)
    if (b->rs_group == RS_OUT && b->format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && !b->fg_alpha && fg_alpha_now()) return true;
    return (b->rs_group && (b->sx != rs_want(b, 0) || b->sy != rs_want(b, 1))) || b->add_stencil != wants_stencil(t);
}

// Which scale a texture takes (RS_*): the game's screen-sized targets are 16:9 2D images or 2D arrays (BOTW renders
// some half-size passes into layers of 800x450x2 arrays) with the compressible flag (render targets) or the display
// flag; shadow maps are square depth render targets, 512 or more (BOTW's sun cascades; its 192x192 depth target is no
// shadow map), and the cascades' half-size copy is a square R16 2D array of 3 layers, one per cascade (no
// render-target flag; a looser rule also took a 1024x1024x8 R16 array filled once at load, which a change of the
// setting then made again empty: the terrain went). Everything else keeps its guest size: LUTs, cubemaps, the small
// odd-sized steps of the bloom and exposure chains (sampled with normalized coordinates, they work at any size).
// SAVAGEWIND_NO_SCALE=1: none scaled.
// The sun cascades' half-size copy (R16 2D array of 3 layers, square, 256 or more: 448x448x3 in BOTW): a pass takes the
// max of each 2x2 of the cascades into it, and water, terrain, grass and the other forward-shaded surfaces do their
// shadow comparisons on it.
bool vk_is_shadow_copy(const NvnTexture *t) {
    return t && t->target == 4 && t->format == 0x06 && t->samples <= 1 && t->width == t->height && t->width >= 256 &&
           t->depth == 3;
}

// Above the console's shadow resolution, the copy's readers compare against the cascades themselves (exec.c
// shadow_copy_source): already a depth image, already at the chosen size, sampled at the same normalized coordinates and
// layers. The copy stays at the game's size. Scaling the copy with the cascades instead (as before) made it 4096x4096x3
// at Extreme, drawn every frame and sampled by every forward-shaded pixel: 1.5-1.7 ms of GPU on an RTX 5090 at
// 5120x2160. SAVAGEWIND_NO_SHADOW_DIRECT=1: the scaled copy, as before.
bool vk_shadow_direct(void) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_NO_SHADOW_DIRECT") == NULL;
    return on;
}

// The cascades t are made bigger than the game's (Shadow resolution above Console); at Console the copy's readers keep it
bool vk_shadow_scaled(const NvnTexture *t) { return t && g_shadow_size > t->width; }

static uint8_t tex_scale_group(const NvnTexture *t) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_NO_SCALE") == NULL;
    if (!on) return RS_NONE;
    if ((t->target == 1 || t->target == 4) && t->samples <= 1 && (t->flags & 8) && renderer_format_is_depth(t->format) &&
        t->width == t->height && t->width >= 512)
        return RS_SHADOW;
    if (!vk_shadow_direct() && vk_is_shadow_copy(t)) return RS_SHADOW;  // (the copy's readers use the cascades instead)
    if ((t->target != 1 && t->target != 4) || t->samples > 1 || !(t->flags & 9) || t->width < 32 || t->height < 16) return RS_NONE;
    if (t->target == 1 && t->width == 2250 && t->height == 1080) return RS_MAP;  // (and its depth target, if any)
    if (t->target == 1 && t->width == 288 && t->height == 288 && t->format == 0x3d) return RS_MAP;  // (the minimap's)
    float a = (float)t->width / (float)t->height;
    // Gameplay > Sharper text: the layouts' captures (ui2d panes drawn into a target of their own and then onto the
    // screen: about 40, from 23x15 to 940x180; the map screen draws text into several), RGBA8 render targets of the
    // pane's size at 1080p. At their guest size their text was drawn at 1080p and stretched, soft next to the text
    // drawn straight onto the screen at the window's resolution (#1316).
    // Not the square ones: those hold no text but the stamina wheel's pieces (48x48 and 24x24), cut into halves that
    // meet between two texels of the pane's own size only; larger, a light line ran down the wheel (#1695, #1552).
    if (g_settings.sharper_text && t->target == 1 && t->format == 0x25 && t->flags == 8 && t->depth <= 1 &&
        t->layout.levels == 1 && t->width != t->height && (a < 1.74f || a > 1.81f))
        return RS_MAP;
    if (a < 1.74f || a > 1.81f) return RS_NONE;
    if (t->flags & 1) return RS_OUT;  // NVN_TEXTURE_FLAGS_DISPLAY: the images the game presents
    for (int k = 0; k < 4; k++)       // the final image's 1920x1080 and its halves (rounded either way)
        if ((t->width == 1920u >> k || t->width == (1920u + (1u << k) - 1) >> k) &&
            (t->height == 1080u >> k || t->height == (1080u + (1u << k) - 1) >> k))
            return RS_OUT;
    return RS_SCENE;
}

bool renderer_texture_first_write(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    uint64_t total_frames = renderer_present_count();
    if (!b || !b->presented || (b->sx == b->sy) || b->touched_frame == total_frames + 1) return false;
    b->touched_frame = total_frames + 1;
    return true;
}

// Bumped when the scene's render targets should start clean (a level change: a game-specific hook; none yet).
static uint32_t g_level_gen = 1;

// (Link's Awakening cleared its scaled scene targets at their first use in each frame. BOTW keeps data in them from
// frame to frame, as on the Switch, where nothing clears them: opt-in, SAVAGEWIND_FRAME_CLEAR=1.)
bool renderer_texture_frame_fresh(NvnTexture *t) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_FRAME_CLEAR") != NULL;
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    uint64_t total_frames = renderer_present_count();
    if (!on || !b || !b->scalable || b->frame_cleared == total_frames + 1) return false;
    b->frame_cleared = total_frames + 1;
    return true;
}

bool renderer_texture_level_fresh(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    static int keep = -1;
    if (keep < 0) keep = getenv("SAVAGEWIND_KEEP_TARGETS") != NULL;
    if (!b || keep || b->level_gen == g_level_gen) return false;
    if (!b->scalable) { b->level_gen = g_level_gen; return false; }
    bool fresh = b->level_gen != 0;
    b->level_gen = g_level_gen;
    return fresh;
}

void renderer_texture_mark_presented(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    if (b) b->presented = true;
}

bool renderer_texture_presented(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    return b && b->presented;
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    // (the image's own size over the guest's, not b->sx / b->sy: the image is made at whole texels (create_image's
    //  lroundf), up to half a texel off the wanted scale, and the viewport, the copies and the ray tracing's pixels
    //  have to land on the image's texels: 1600 x 1.70667 is 2730.67, the image 2731 wide. A message's glow is blurred in
    //  seven passes from one 140x37 capture to another: at 1280x720 each drew over 24.67 of the 25 rows and the next read all
    //  25, so with Sharper text the glow slid away from its text)
    if (b && b->scalable && t->width && t->height) { *sx = (float)b->width / (float)t->width; *sy = (float)b->height / (float)t->height; }
    else { *sx = 1; *sy = 1; }
}

// ================================================================== images
void vk_image_init_layout(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_NONE, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = img,
                               .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    rec_CmdPipelineBarrier2(cb, &di);
}

// Images destroyed by the guest are kept until the submissions that may use them have completed.
typedef struct { VkImage img; VmaAllocation mem; VkImageView view; uint64_t seq; } Dead;
static Dead *dead;
static int ndead, cap_dead;
static void views_forget(TexBackend *b);
static void evict_idle_images(void);
static bool image_format_fallback_error(VkResult r);
static bool image_out_of_memory(VkResult r);
static void log_memory_budget(const char *when);

static VmaPool image_priority_pools[VK_MAX_MEMORY_TYPES];
static bool image_priority_pool_failed[VK_MAX_MEMORY_TYPES];

static VmaAllocationCreateInfo image_allocation_info(const VkImageCreateInfo *ci) {
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
#ifdef VK_EXT_memory_priority
    if (!g_vk.memory_priority) return ai;
    uint32_t memory_type;
    VkResult r = vmaFindMemoryTypeIndexForImageInfo(g_vk.vma, ci, &ai, &memory_type);
    if (r != VK_SUCCESS) {
        LOG("[vk] could not select low-priority image memory type (%d); using default allocation\n", r);
        return ai;
    }
    if (!image_priority_pools[memory_type] && !image_priority_pool_failed[memory_type]) {
        VmaPoolCreateInfo pi = {.memoryTypeIndex = memory_type, .priority = 1.0f};
        r = vmaCreatePool(g_vk.vma, &pi, &image_priority_pools[memory_type]);
        if (r != VK_SUCCESS) {
            image_priority_pool_failed[memory_type] = true;
            LOG("[vk] could not create high-priority image memory pool for type %u (%d); using default allocation\n",
                memory_type, r);
        }
    }
    if (image_priority_pools[memory_type]) ai.pool = image_priority_pools[memory_type];
#endif
    return ai;
}

void vk_collect_dead(void) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < ndead; i++) {
        if (dead[i].seq > done) { dead[k++] = dead[i]; continue; }
        if (dead[i].view) vkDestroyImageView(g_vk.dev, dead[i].view, NULL);
        else vmaDestroyImage(g_vk.vma, dead[i].img, dead[i].mem);
    }
    ndead = k;
    vk_gmem_sparse_collect();
}

static uint64_t storage_size(const NvnTexture *t);
static bool storage_readable(NvnTexture *t, uint64_t total);

// (control `memstats`) texture memory by kind: what an image holds of its memory, until it is destroyed
static void texmem_note(const NvnTexture *t, TexBackend *b, bool depthfmt) {
    VmaAllocationInfo mi;
    vmaGetAllocationInfo(g_vk.vma, b->mem, &mi);
    VkFormat f = b->format;
    b->mem_kind = b->astc_bw ? TM_ASTC_RGBA8
                : f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK ? TM_ASTC_NATIVE
                : f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK ? TM_BC
                : depthfmt || (t->flags & 9) ? TM_RT : TM_OTHER;  // (NVN compressible or display flag: render targets)
    b->mem_bytes = (int64_t)mi.size;
    b->mem_src = b->astc_bw ? (int64_t)storage_size(t) : 0;
    texmem_add(b->mem_kind, b->mem_bytes, 1);
    if (b->mem_src) texmem_add(TM_ASTC_SRC, b->mem_src, 1);
}
static void texmem_forget(TexBackend *b) {
    if (!b->mem_bytes) return;
    texmem_add(b->mem_kind, -b->mem_bytes, -1);
    if (b->mem_src) texmem_add(TM_ASTC_SRC, -b->mem_src, -1);
    b->mem_bytes = b->mem_src = 0;
}

static bool is_bc_or_astc(VkFormat f) {
    return (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK) ||
           (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK);
}

// The sRGB / UNORM counterpart of a colour format (VK_FORMAT_UNDEFINED: none). (g_vk.lean_usage format lists)
static VkFormat srgb_twin(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_A8B8G8R8_SRGB_PACK32;
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    default: return VK_FORMAT_UNDEFINED;
    }
}

bool vk_tex_rt_scope;
uint64_t vk_r8dcc_made;  // (opt r8_dcc) images made with its list since the start (exec.c renderer_stats)

VkFormat vk_view_format(TexBackend *b, VkFormat want) {
    if (!b) return want;
    if (b->hdr_upgraded) return b->format;  // (RGBA16F: no 10-bit view of it is format-compatible)
    // (opt r8_dcc) asked for a view in a format other than its own and its twin: never an r8_dcc list (made again)
    if (want != b->format && !b->no_r8dcc && want != srgb_twin(b->format)) b->no_r8dcc = true;
    if (!b->nview_fmt || want == b->format) return want;
    for (int i = 0; i < b->nview_fmt; i++) if (b->view_fmt[i] == want) return want;
    extern uint64_t prof_view_unlisted;
    prof_view_unlisted++;
    static int nr8;
    if (b->r8dcc && nr8++ < 20)
        LOG("[vk] r8_dcc: view format %d of a %ux%u image of format %d asked for, not in the list r8_dcc gave it: its own "
            "instead (an unlisted view); made again, it gets no list\n", want, b->width, b->height, b->format);
    static int nlog;  // (once an image: the view reads its bits as another format, a wrong picture)
    if (!b->unlisted_noted && nlog++ < 20)
        LOG("[vk] view format %d of a %ux%u image of format %d not in its list: its own instead\n", want, b->width,
            b->height, b->format);
    b->unlisted_noted = true;
    return b->format;
}

// A HUD button drawing (glyphs_apply_layout)? Sharper menus must leave those alone, or they keep the Switch's icons (#613).
// They are recognised deswizzled, so the check can't be made on the texels as stored.
static bool hud_button_texture(NvnTexture *t) {
    if (t->format != 0x01 || t->width > 100 || t->height > 100 || t->target != 1 || !t->addr) return false;
    LevelLayout l = tegra_level(&t->layout, 0);
    if (l.d > 1) return false;  // (the buffer below holds one 2D level: a small R8 volume overran it)
    uint8_t *lin = malloc((uint64_t)l.wb * l.hb);
    if (!lin) return false;
    tegra_deswizzle((const uint8_t *)(uintptr_t)t->addr, lin, l.wb, l.hb, l.d, 1, l.block_height_log2, l.block_depth_log2);
    bool icon = glyphs_is_layout_icon(l.w, l.h, lin, l.wb);
    free(lin);
    return icon;
}

// The HUD's partial hearts are two copies of a half heart (Nt_HeartNew_01: R8G8 48x48, alpha in G), the right one
// mirrored, cut hard between columns 23 and 24. Drawn larger than 1:1, the linear filter blends that edge with the
// transparent column next to it, so both halves fade out at the centre and a seam shows. The layout's masks clip each
// half at the centre, except while the heart's healing preview turns them: then only the texture's own edge parts the
// two halves, and the empty part is two see-through halves, which must neither overlap nor leave a gap. So the image
// is HEART_SCALE times wider (the seam runs down it; heights stay), the heart filtered as before but cut sharply at
// the centre, the column past the cut repeating the last one: the filter's edge there is 1/HEART_SCALE of a texel.
#define HEART_SCALE 64
static bool heart_half_known(uint32_t w, uint32_t h, const uint8_t *lin, uint32_t row) {
    if (w != 48 || h != 48) return false;
    uint64_t hash = 0xcbf29ce484222325ull;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w * 2; x++) hash = (hash ^ lin[(uint64_t)y * row + x]) * 0x100000001b3ull;
    return hash == 0x1f80ff910561d6e6ull;
}

// Where the image could not be made larger (create_image): column 24 repeats column 23, enough while the masks clip.
static void heart_half_pad(uint8_t *lin, uint32_t row) {
    for (uint32_t y = 0; y < 48; y++) memcpy(lin + (uint64_t)y * row + 24 * 2, lin + (uint64_t)y * row + 23 * 2, 2);
}

// lin: the 48x48 texels; big: 48 * HEART_SCALE x 48 texels. Each half is filtered on its own (clamped to its columns).
static void heart_half_enlarge(const uint8_t *lin, uint32_t row, uint8_t *big) {
    const uint32_t n = 48 * HEART_SCALE;
    for (uint32_t x = 0; x < n; x++) {
        uint32_t sx = x == n / 2 ? x - 1 : x;  // (the column past the cut: the last one's texels)
        int lo = sx < n / 2 ? 0 : 24, hi = lo + 23;
        float fx = (sx + 0.5f) / HEART_SCALE - 0.5f;
        int x0 = (int)floorf(fx);
        float wx = fx - x0;
        int xa = x0 < lo ? lo : x0 > hi ? hi : x0, xb = x0 + 1 < lo ? lo : x0 + 1 > hi ? hi : x0 + 1;
        for (uint32_t y = 0; y < 48; y++)
            for (int c = 0; c < 2; c++) {
                float va = lin[(uint64_t)y * row + xa * 2 + c], vb = lin[(uint64_t)y * row + xb * 2 + c];
                big[((uint64_t)y * n + x) * 2 + c] = (uint8_t)(va + (vb - va) * wx + 0.5f);
            }
    }
}

// At create_image: the texture is that half heart (its texels are in place by then)
static bool heart_half_texture(NvnTexture *t) {
    if (t->format != 0x0D || t->width != 48 || t->height != 48 || t->layout.levels != 1 || t->target != 1 ||
        nvn_texture_flags_pitch(t->flags) || !storage_readable(t, storage_size(t)))
        return false;
    LevelLayout l = tegra_level(&t->layout, 0);
    uint8_t *lin = malloc((uint64_t)l.wb * l.hb * 2);
    if (!lin) return false;
    tegra_deswizzle((const uint8_t *)(uintptr_t)t->addr, lin, l.wb, l.hb, l.d, 2, l.block_height_log2, l.block_depth_log2);
    bool known = heart_half_known(l.w, l.h, lin, l.wb * 2);
    free(lin);
    return known;
}

static void create_image(NvnTexture *t, TexBackend *b) {
    VkFmt mf = fmt_of(t->format);
    b->scalable = b->rs_group != RS_NONE;
    // (RS_SHADOW: the cascades' width, also for their half-size copy, so that both grow by the same factor)
    b->guest_w = b->rs_group == RS_SHADOW && !renderer_format_is_depth(t->format) ? t->width * 2 : t->width;
    b->sx = rs_want(b, 0);
    b->sy = rs_want(b, 1);
    uint32_t tw = t->width ? t->width : 1, th = t->height ? t->height : 1;
    if (b->scalable) {
        tw = (uint32_t)lroundf(tw * b->sx); th = (uint32_t)lroundf(th * b->sy);
        if (tw < 1) tw = 1;
        if (th < 1) th = 1;
    }
    VkImageType type = VK_IMAGE_TYPE_2D;
    uint32_t layers = 1, depth = 1;
    switch (t->target) {
    case 0: type = VK_IMAGE_TYPE_1D; th = 1; break;
    case 2: type = VK_IMAGE_TYPE_3D; depth = t->depth ? t->depth : 1; break;
    case 3: type = VK_IMAGE_TYPE_1D; layers = t->height ? t->height : 1; th = 1; break;
    case 4: case 6: layers = t->depth ? t->depth : 1; break;
    case 8: layers = 6; break;
    case 9: layers = t->depth ? t->depth : 6; break;
    default: break;
    }
    uint32_t levels = t->levels ? t->levels : 1;
    {   // never more levels than the size allows (scaled targets, odd guest values)
        uint32_t m = 1, sz = tw > th ? tw : th;
        if (depth > sz) sz = depth;
        while (sz > 1) { sz >>= 1; m++; }
        if (levels > m) levels = m;
    }
    uint32_t samples = t->samples > 1 ? t->samples : 1;
    if (samples > 1) levels = 1;
    VkFormat vf = mf.vf;
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    b->astc_bw = b->astc_bh = 0;
    b->bc4_cpu = false;
    {   // SAVAGEWIND_VK_BC4_CPU=1: BC4 (the game's fonts, many sprites) decoded on the CPU into R8, to tell a driver's
        // BC4 sampling apart from the rest of the path (the view's swizzle, the shaders)
        // On by default on Mali-G610: its own BC4 sampling came out as blocky garbage around text (NPCs' lines, the
        // Game Over title); =0 turns it off.
        static int bc4cpu = -1;
        if (bc4cpu < 0) {
            const char *e = getenv("SAVAGEWIND_VK_BC4_CPU");
            bc4cpu = e ? atoi(e) != 0 : g_vk.is_mali;
        }
        if (bc4cpu && !b->gpu_bc4 && (t->format == 0x49 || t->format == 0x4A) && t->layout.fmt && t->layout.fmt->bpb == 8) {
            b->bc4_cpu = true;
            vf = t->format == 0x4A ? VK_FORMAT_R8_SNORM : VK_FORMAT_R8_UNORM;
            static int nlog;
            if (nlog++ < 20) LOG("[vk] BC4 texture %ux%u (nvn %#x) at %llx: decoded on the CPU to R8\n", t->width, t->height,
                                 t->format, (unsigned long long)t->addr);
        }
    }
    // Gameplay > Sharper text: a font sheet of the game (BC4, or R8 for NormalS_00) gets an image larger than the game
    // knows of. Its texture coordinates are fractions of the sheet, so nothing else changes.
    b->text_scale = 0;
    b->text_info = NULL;
    b->text_wait = 0;
    b->enl_key = 0;
    uint64_t sheet_bytes = (uint64_t)t->width * t->height / (t->format == 0x49 ? 2 : 1);
    if (g_settings.sharper_text && !b->gpu_bc4 && (t->format == 0x49 || t->format == 0x01) && t->pool &&
        t->layout.levels == 1 && t->addr >= t->pool->storage && t->addr + sheet_bytes <= t->pool->storage + t->pool->size &&
        text_sheet_known((const uint8_t *)(uintptr_t)t->addr, sheet_bytes)) {
        b->text_scale = (uint8_t)g_settings.sharper_text;
        b->text_info = text_sheet_info((const uint8_t *)(uintptr_t)t->addr, sheet_bytes);
        b->bc4_cpu = t->format == 0x49;
        vf = VK_FORMAT_R8_UNORM;
        LOG("[vk] sharper text: font sheet %ux%u (nvn %#x) enlarged %ux\n", t->width, t->height, t->format, b->text_scale);
        tw *= b->text_scale;
        th *= b->text_scale;
        // Mip levels down to the sheet's own size. Text is often drawn smaller than an enlarged sheet (at 1440p, about
        // 1.25 times the original): without them, its edges alias into stair steps on every diagonal.
        levels = b->text_scale == 4 ? 3 : 2;
    }
    // Gameplay > Sharper menus: the same for the menus' one-channel textures (shapes, frames, glows), not small ones
    // (nothing to gain)
    b->menu_tex = false;
    if (!b->text_scale && g_settings.sharper_menus && !b->gpu_bc4 && (t->format == 0x49 || t->format == 0x01) && t->pool &&
        t->layout.levels == 1 && t->width >= 16 && t->height >= 16 && t->addr >= t->pool->storage &&
        t->addr + sheet_bytes <= t->pool->storage + t->pool->size &&
        menu_tex_known((const uint8_t *)(uintptr_t)t->addr, sheet_bytes) && !hud_button_texture(t)) {
        b->text_scale = (uint8_t)g_settings.sharper_menus;
        b->menu_tex = true;
        static int nlog;
        if (nlog++ < 400) LOG("[vk] sharper menus: %ux%u (nvn %#x) enlarged %ux\n", t->width, t->height, t->format, b->text_scale);
        b->bc4_cpu = t->format == 0x49;
        vf = VK_FORMAT_R8_UNORM;
        tw *= b->text_scale;
        th *= b->text_scale;
        levels = b->text_scale == 4 ? 3 : 2;
    }
    // Gameplay > Sharper text, the button icons: glyphs.c draws their sheet (External_00), and the HUD's own button
    // textures (the action prompt's button, 48x48, shown at about 56 pixels at 1440p), at the larger size instead of
    // enlarging them, so they get an image of that size, with mip levels like the font sheets
    b->glyph_scale = 0;
    bool glyph_sheet = g_settings.sharper_text && t->format == 0x49 && t->pool &&
                       glyphs_sheet_known(t->addr, t->pool->storage, t->pool->storage + t->pool->size, t->format, t->width, t->height);
    bool hud_icon = g_settings.sharper_text && !glyph_sheet && t->format == 0x01 && !nvn_texture_flags_pitch(t->flags) && t->pool &&
                    t->addr >= t->pool->storage && t->addr + tegra_layer_size(&t->layout) <= t->pool->storage + t->pool->size &&
                    hud_button_texture(t);
    if (!b->text_scale && g_settings.sharper_text && !b->gpu_bc4 && t->layout.levels == 1 && (glyph_sheet || hud_icon)) {
        b->glyph_scale = (uint8_t)g_settings.sharper_text;
        b->bc4_cpu = glyph_sheet;
        vf = VK_FORMAT_R8_UNORM;
        LOG("[vk] sharper text: button %s %ux%u drawn %ux\n", glyph_sheet ? "glyph sheet" : "texture", t->width, t->height,
            b->glyph_scale);
        tw *= b->glyph_scale;
        th *= b->glyph_scale;
        levels = b->glyph_scale == 4 ? 3 : 2;
    }
    b->heart_half = !b->text_scale && !b->scalable && heart_half_texture(t);
    if (b->heart_half) {
        LOG("[vk] half heart: %ux wider, cut sharply at the centre\n", HEART_SCALE);
        tw = 48 * HEART_SCALE;
    }
    bool astc_vf = vf >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && vf <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
    if (!b->bc4_cpu && (!format_supports(vf, need) || (astc_vf && astc_cpu_forced()))) {
        bool astc = astc_vf;
        const FormatInfo *fi = t->layout.fmt;
        if (astc && fi && fi->bpb == 16) {  // desktop GPUs: decoded on the CPU into an RGBA8 image of the same colour space
            b->astc_bw = fi->bw;
            b->astc_bh = fi->bh;
            b->astc_srgb = t->format >= 0x87;
            vf = b->astc_srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        } else {
            static int nlog;
            if (nlog++ < 20) LOG("[vk] format %d (nvn %#x) not supported: RGBA8 instead\n", vf, t->format);
            vf = VK_FORMAT_R8G8B8A8_UNORM;
        }
    }
    bool depthfmt = renderer_format_is_depth(t->format);
    b->add_stencil = wants_stencil(t);
    if (b->add_stencil) vf = VK_FORMAT_D32_SFLOAT_S8_UINT;
    // HDR (hdr.c): the game's final image is linear 10-bit (A2B10G10R10) with the HUD already drawn into it. Made
    // RGBA16F, the extended tonemap's highlights survive the HUD and the game's sRGB copy into the 8-bit present image.
    bool hdr_up = false;
    // The 3D scene's own tonemap target is at RS_SCENE (1600x900 docked), not the final image: make it RGBA16F too, so
    // the extended curve's highlights reach the game's upscale/FXAA pass and the HUD. (Smaller 10-bit scene targets
    // are effects/copies and stay as they are.)
    bool hdr_scene = b->rs_group == RS_SCENE && t->width >= 1600 && t->height >= 900;
    if (!depthfmt && (b->rs_group == RS_OUT || hdr_scene) && vf == VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
        (vk_hdr_targets_wanted() || (b->rs_group == RS_OUT && fg_alpha_now()))) {
        VkFormat hf = VK_FORMAT_R16G16B16A16_SFLOAT;
        if (format_supports(hf, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            vf = hf;
            hdr_up = true;
        }
    }
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (depthfmt) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else if (format_supports(vf, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkImageCreateFlags flags = 0;
    if (!depthfmt) flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;  // format views (NVN texture views, raw sRGB views)
    // Square 2D arrays of 6 layers or more are made cube compatible (cube views of them can come). On AMD's own driver
    // only cubemaps, cube arrays and arrays of whole cubes (6n layers) are: BOTW's terrain material arrays (512x512 and
    // 1024x1024 BC1, 83 layers, all levels) were cube compatible too, and on AMD's Windows driver (an RX 580, a 7800 XT)
    // rocks, cliffs, ground and grass, all of which sample those arrays, got rainbow blocks that came and went with the
    // mip level sampled, and nowhere else (#59). The cube flag changes how AMD lays such an image out; NVIDIA and RADV
    // draw it right, and keep the rule they had. SAVAGEWIND_CUBE_ALL=1: every square array of 6+ layers, on any driver;
    // SAVAGEWIND_CUBE_STRICT=1: only 6n layers and cube targets, on any driver (testing).
    static int cube_strict = -1;
    if (cube_strict < 0) {
        cube_strict = getenv("SAVAGEWIND_CUBE_ALL") ? 0 : getenv("SAVAGEWIND_CUBE_STRICT") ? 1 : g_vk.amd_proprietary;
        LOG("[vk] cube-compatible arrays: %s\n", cube_strict ? "cube targets and 6n layers only" : "every square array of 6+ layers");
    }
    if (type == VK_IMAGE_TYPE_2D && layers >= 6 && tw == th && samples == 1 &&
        (!cube_strict || t->target == 8 || t->target == 9 || layers % 6 == 0))
        flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    b->slices_renderable = type == VK_IMAGE_TYPE_3D && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    if (b->slices_renderable) flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;  // (Vulkan 1.1) 2D views of slices
    // g_vk.lean_usage: colour targets may only be viewed as their own format and its sRGB / UNORM twin, listed in a
    // VkImageFormatListCreateInfo (no twin: not mutable at all), as LAS Recomp 03ee802f. Mesa's AMD driver keeps DCC
    // for such images before RDNA3 and turns it off for a bare MUTABLE_FORMAT (radv_are_formats_dcc_compatible):
    // without it every render target went uncompressed and every clear wrote the whole image. Views in any other
    // format fall back to the image's own (vk_view_format, logged). Only render targets (DCC is for them; BOTW reads
    // the blocks of a BC4 texture through an RGBA16 view, which a list would refuse), and not one in a feedback loop
    // (vk_texture_drop_format_list). =2: only targets with NVN_TEXTURE_FLAGS_COMPRESSIBLE (0x8); the rest stay mutable.
    VkImageFormatListCreateInfo fl = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    b->nview_fmt = 0;
    bool listed = g_vk.lean_usage == 1 || (g_vk.lean_usage == 2 && (t->flags & 8));
    if ((usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && listed && !b->feedback_seen) {
        VkFormat twin = srgb_twin(vf);
        b->view_fmt[0] = vf;
        b->view_fmt[1] = twin;
        b->nview_fmt = twin != VK_FORMAT_UNDEFINED ? 2 : 1;
        if (b->nview_fmt == 1) flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        else fl.viewFormatCount = 2, fl.pViewFormats = b->view_fmt;
    }
    // (opt r8_dcc) The same list for a colour target the game gives no flags at all (lean_usage 2 leaves those mutable
    // with no list, which RADV gives no DCC before RDNA3: radv_are_formats_dcc_compatible), where nothing says it is
    // ever viewed in another format: made to be drawn into (in begin_pass, or made again once the GPU drew it), never
    // uploaded from guest memory, no view in another format asked for so far, a plain 2D image of one layer and sample
    // larger than 512x512 (RADV's DCC threshold), no block, linear, decoded, enlarged or HDR image. BOTW's 2400x1140 R8
    // (cleared every frame, 0.17 ms on the Steam Deck: no DCC, so no fast clear). With DCC, RADV fast-clears it in the
    // GENERAL layout (comp-to-single on RDNA2: radv_layout_can_fast_clear). It acts where an image is made, so a flip
    // reaches images made after it (a start with SAVAGEWIND_OPT_ON=r8_dcc reaches all). A view in another format asked
    // for later gets the image's own (vk_view_format: logged, an unlisted view in the stats), and the image no list
    // when it is made again. r8_dcc 2: R8_UNORM targets only.
    b->r8dcc = false;
    if (!b->nview_fmt && OPT_VAL(R8_DCC) && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && t->flags == 0 &&
        (vk_tex_rt_scope || b->gpu_owned) && !b->uploaded && !b->no_r8dcc && !b->feedback_seen && !b->presented &&
        type == VK_IMAGE_TYPE_2D && layers == 1 && depth == 1 && samples == 1 &&
        (OPT_VAL(R8_DCC) != 2 || vf == VK_FORMAT_R8_UNORM) &&
        (uint64_t)tw * th > 512 * 512 && !hdr_up && !b->bc4_cpu && !b->gpu_bc4 && !b->text_scale && !b->heart_half &&
        !b->astc_bw && !is_bc_or_astc(vf)) {
        VkFormat twin = srgb_twin(vf);
        b->view_fmt[0] = vf;
        b->view_fmt[1] = twin;
        b->nview_fmt = twin != VK_FORMAT_UNDEFINED ? 2 : 1;
        if (b->nview_fmt == 1) flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        else fl.viewFormatCount = 2, fl.pViewFormats = b->view_fmt;
        b->r8dcc = true;
        static int nlog;
        if (nlog++ < 40)
            LOG("[vk] r8_dcc: colour target #%llu %ux%u (image %ux%u, nvn fmt %#x, flags 0) made with %u listed view "
                "format(s) (format %d)\n", (unsigned long long)t->debug_id, t->width, t->height, tw, th, t->format,
                b->nview_fmt, (int)vf);
    }
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = fl.viewFormatCount ? &fl : NULL,
                            .flags = flags, .imageType = type, .format = vf,
                            .extent = {tw, th, depth}, .mipLevels = levels, .arrayLayers = layers,
                            .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const bool sparse = plat_guest_sparse_heap_enabled() || g_vk.heap_mirror;
    VmaAllocationCreateInfo ai = image_allocation_info(&ci);
    // 2D color targets may be sampled by the draws that render into them (exec.c resolve_feedback: a feedback loop)
    b->feedback_ok = g_vk.feedback_loop && type == VK_IMAGE_TYPE_2D && samples == 1 && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    if (b->feedback_ok) ci.usage |= VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    VkResult r = vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL);
    if (sparse && image_out_of_memory(r)) {
        log_memory_budget("at image allocation failure");
        LOG("[vk] image allocation ran out of memory (%ux%ux%u, %u layers, %u levels); draining GPU work and retrying\n",
            tw, th, depth, layers, levels);
        (void)vk_gmem_sparse_trim(UINT64_MAX);
        renderer_flush();
        vk_collect_dead();
        evict_idle_images();
        VmaAllocationCreateInfo retry_ai = ai;
#ifdef VK_EXT_memory_priority
        if (g_vk.memory_priority) {
            retry_ai.pool = VK_NULL_HANDLE;
            retry_ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
            retry_ai.priority = 1.0f;
            LOG("[vk] retrying image as dedicated high-priority memory\n");
        }
#endif
        r = vmaCreateImage(g_vk.vma, &ci, &retry_ai, &b->image, &b->mem, NULL);
    }
    // (still out of memory: any memory the image may live in, system memory included. An AMD APU with 256 MB set aside
    // for video in its BIOS has 512 MB of device-local memory in all: a 1024x1024x83 texture array ended the game ~50 s
    // in, "the GPU ran out of memory", #1592.)
    if (image_out_of_memory(r)) {
        VmaAllocationCreateInfo host_ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
        r = vmaCreateImage(g_vk.vma, &ci, &host_ai, &b->image, &b->mem, NULL);
        static int nlog;
        if (nlog++ < 8)
            LOG("[vk] video memory full: %ux%ux%u image (%u layers) put in system memory: %s\n", tw, th, depth, layers,
                r == VK_SUCCESS ? "done" : "failed too");
    }
    if ((sparse ? image_format_fallback_error(r) : r != VK_SUCCESS) && b->feedback_ok) {
        b->feedback_ok = false;
        ci.usage &= ~VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
        r = vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL);
    }
    if (sparse ? image_format_fallback_error(r) : r != VK_SUCCESS) {
        LOG("[vk] image creation failed (%d): nvn fmt %#x %ux%ux%u target %u\n", r, t->format, t->width, t->height, t->depth, t->target);
        ci.format = vf = VK_FORMAT_R8G8B8A8_UNORM;
        ci.pNext = NULL;  // (the fallback image is mutable as before, no format list)
        ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        b->nview_fmt = 0;
        b->r8dcc = false;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.flags &= ~VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        ai = image_allocation_info(&ci);
        r = vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL);
        depthfmt = false;
        hdr_up = false;
    }
    if (r != VK_SUCCESS) {
        if (sparse && image_out_of_memory(r)) log_memory_budget("after allocation retry failed");
        if (sparse) LOG("[vk] image creation failed (%d): nvn fmt %#x %ux%ux%u target %u\n", r, t->format, t->width, t->height, t->depth, t->target);
        VK_CHECK(r);
    }
    b->cube_ok = (ci.flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0;
    if (b->r8dcc) vk_r8dcc_made++;
    b->not_attachable = !(ci.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
    static uint64_t serials;
    b->serial = __atomic_add_fetch(&serials, 1, __ATOMIC_RELAXED);
    vk_tex_wrote(b);  // (made again: whatever it held is gone, and the clears below write it)
    b->format = vf;
    texmem_note(t, b, depthfmt);
    b->hdr_upgraded = hdr_up;
    b->fg_alpha = fg_alpha_now();
    b->width = tw; b->height = th; b->depth = depth; b->layers = layers; b->levels = levels; b->samples = samples;
    b->aspect = depthfmt ? aspect_of(b->add_stencil ? 0x35 : t->format) : VK_IMAGE_ASPECT_COLOR_BIT;
    b->base_type = type == VK_IMAGE_TYPE_1D ? (layers > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                 : type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                 : t->target == 8 ? VK_IMAGE_VIEW_TYPE_CUBE : t->target == 9 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                 : layers > 1 || t->target == 4 || t->target == 6 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(vk_upload_cmd(), b->image, b->aspect);
    // New float colour targets start zeroed too: fresh memory holds whatever the last image there left, NaN and Inf
    // included. BOTW makes its sky / ambient targets again when it comes back from the pause menu and blends their
    // first contents into the 1x1 colours the CPU reads back (exec.c readbacks_apply): a NaN there stayed for good and
    // washed the picture out (white, or neon green and yellow), about every other time at 2560 x 1440.
    bool float_rt = (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && format_is_float(vf);
    // Not 3D images: BOTW's sky table (256x32x16 RGBA16F, the atmosphere's scattering) is one, filled from the CPU right
    // after this clear. AMD's Windows driver (RX 6600, 26.6.2) kept part of the clear through that copy: read back from
    // the GPU, 40% of the table was wrong (whole rows empty), the sky came out grey or black everywhere, from Alpha 4 on
    // (#359, #665); not cleared, the table read back whole and the sky was right. On NVIDIA it reads back whole either
    // way. 3D targets the game draws into start as they did before Alpha 4. SAVAGEWIND_VK_CLEAR_3D=1: cleared too.
    static int clear_3d = -1;
    if (clear_3d < 0) {
        clear_3d = getenv("SAVAGEWIND_VK_CLEAR_3D") ? atoi(getenv("SAVAGEWIND_VK_CLEAR_3D")) != 0 : 0;
        if (clear_3d) LOG("[vk] new 3D images cleared too (SAVAGEWIND_VK_CLEAR_3D)\n");
    }
    if (type == VK_IMAGE_TYPE_3D && !clear_3d) float_rt = false;
    b->cleared_new = depthfmt || b->scalable || float_rt;
    if ((b->scalable || float_rt) && !depthfmt) {  // (scalable: made again at a new scale, no stale memory in what frames keep)
        VkCommandBuffer cb = vk_upload_cmd();
        VkClearColorValue zero = {{0}};
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        rec_CmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        vk_full_barrier(cb);
    }
    {   // (debugging) SAVAGEWIND_DEBUG_NEW_FILL=1: every new colour image starts magenta (texels nothing wrote yet)
        static int fill = -1;
        if (fill < 0) fill = getenv("SAVAGEWIND_DEBUG_NEW_FILL") != NULL;
        if (fill && !depthfmt && !is_bc_or_astc(vf)) {
            VkCommandBuffer cb = vk_upload_cmd();
            VkClearColorValue mag = {{1.0f, 0.0f, 1.0f, 1.0f}};
            VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            rec_CmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &mag, 1, &rg);
            vk_full_barrier(cb);
        }
    }
    if (depthfmt) {
        // New depth / stencil images start zeroed (as fresh memory reads on Apple GPUs). The game builds its depth
        // pyramid with depth-only copies, so the stencil of those images was never written: whatever the memory
        // held, different per image and per run, then failed or passed the depth-of-field passes' stencil test in
        // patches (flicker that came and went between runs, every other frame, below 1x internal resolution).
        VkCommandBuffer cb = vk_upload_cmd();
        VkClearDepthStencilValue zero = {0.0f, 0};
        VkImageSubresourceRange rg = {b->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        rec_CmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        rec_CmdPipelineBarrier2(cb, &di);
    }
}

static void defer(Dead d) {
    extern void vk_pass_barrier_forget(void);
    if (d.img) vk_pass_barrier_forget();  // (the next pass barrier may name the image, in a later submission)
    if (ndead == cap_dead) { cap_dead = cap_dead ? cap_dead * 2 : 256; dead = realloc(dead, cap_dead * sizeof *dead); }
    d.seq = vk_pending_seq();
    dead[ndead++] = d;
}

void vk_defer_image(VkImage img, VmaAllocation mem) { defer((Dead){.img = img, .mem = mem}); }
void vk_defer_view(VkImageView v) { defer((Dead){.view = v}); }

void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv);  // (exec.c: SAVAGEWIND_VK_DEVLOST_TRACE)

static uint32_t level_w(const TexBackend *b, uint32_t lv) { uint32_t v = b->width >> lv; return v ? v : 1; }
static uint32_t level_h(const TexBackend *b, uint32_t lv) { uint32_t v = b->height >> lv; return v ? v : 1; }

static bool image_format_fallback_error(VkResult r) {
    return r == VK_ERROR_FORMAT_NOT_SUPPORTED || r == VK_ERROR_FEATURE_NOT_PRESENT;
}

static bool image_out_of_memory(VkResult r) {
    return r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY;
}

static void log_memory_budget(const char *when) {
    VkPhysicalDeviceMemoryProperties mp;
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {0};
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    vmaGetHeapBudgets(g_vk.vma, budgets);
    LOG("[vk] memory budget %s (VK_EXT_memory_budget %s)\n", when, vram_budget_ext() ? "enabled" : "unavailable; VMA estimates");
#ifdef _WIN32
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};  // (the GPU of an 8 GB laptop takes its memory from the same RAM, #1644)
    if (GlobalMemoryStatusEx(&ms))
        LOG("[vk]   the PC: %llu MB of RAM free of %llu, %llu MB more it can promise (RAM and page file)\n",
            (unsigned long long)(ms.ullAvailPhys >> 20), (unsigned long long)(ms.ullTotalPhys >> 20),
            (unsigned long long)(ms.ullAvailPageFile >> 20));
#endif
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++) {
        LOG("[vk]   heap %u flags %#x (device-local flag %s): size %llu MB, budget %llu MB, usage %llu MB; "
            "VMA blocks %llu MB, allocations %llu MB\n",
            i, mp.memoryHeaps[i].flags, (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? "yes" : "no",
            (unsigned long long)(mp.memoryHeaps[i].size >> 20), (unsigned long long)(budgets[i].budget >> 20),
            (unsigned long long)(budgets[i].usage >> 20), (unsigned long long)(budgets[i].statistics.blockBytes >> 20),
            (unsigned long long)(budgets[i].statistics.allocationBytes >> 20));
    }
}

static void destroy_image(TexBackend *b) {
    for (int i = 0; i < 16; i++)
        if (b->block_lv[i]) {
            destroy_image(b->block_lv[i]);
            free(b->block_lv[i]);
            b->block_lv[i] = NULL;
        }
    b->block = NULL;
    views_forget(b);
    texmem_forget(b);
    tex_track_drop(b);  // (opt tex_track: its pages read-write; uploaded anew, it is protected anew)
    vk_tex_wrote(b);  // (its contents go: evicted, rescaled)
    if (b->image) vk_hdr_image_gone(b->image);  // (a present record may still name it)
    if (b->image || b->mem) defer((Dead){.img = b->image, .mem = b->mem});  // (never the same allocation twice)
    b->image = VK_NULL_HANDLE;
    b->mem = VK_NULL_HANDLE;
}

// One image per memory and shape. On hardware a texture is its memory: every NVNtexture made over the same memory
// with the same shape reads and writes the same texels. BOTW 1.8.2 has several such objects at once (pool entries
// registered with an object it finalized, copies of NVNtexture objects, command buffers recorded before it made its
// frame's render targets again in the same memory), so they all take the same image. An image no texture holds any
// more waits a few frames for the next texture made there, then goes.
#define PARK_FRAMES 4
#define KEY_BUCKETS 4096
static TexBackend *g_keyed[KEY_BUCKETS];
static uint32_t key_bucket(uint64_t addr) { return (uint32_t)((addr >> 9) * 0x9E3779B97F4A7C15ull >> 40) & (KEY_BUCKETS - 1); }
static void key_of(const NvnTexture *t, uint32_t k[7]) {
    k[0] = t->target; k[1] = t->format; k[2] = t->width; k[3] = t->height; k[4] = t->depth; k[5] = t->levels; k[6] = t->samples;
}
static TexBackend *keyed_find(const NvnTexture *t) {
    uint32_t k[7];
    key_of(t, k);
    for (TexBackend *b = g_keyed[key_bucket(t->addr)]; b; b = b->key_next)
        if (b->key_addr == t->addr && !memcmp(b->key, k, sizeof k)) return b;
    return NULL;
}
static void keyed_add(TexBackend *b, const NvnTexture *t) {
    b->key_addr = t->addr;
    key_of(t, b->key);
    uint32_t i = key_bucket(t->addr);
    b->key_next = g_keyed[i];
    g_keyed[i] = b;
}
static void keyed_remove(TexBackend *b) {
    if (!b->key_addr) return;
    for (TexBackend **p = &g_keyed[key_bucket(b->key_addr)]; *p; p = &(*p)->key_next)
        if (*p == b) { *p = b->key_next; break; }
    b->key_addr = 0;
}

// Lists that know each element's slot (index + 1, kept in the element; removal swaps the last one in)
#define SLOT_LIST(name, T, slot)                                                                                    \
    static T **g_##name;                                                                                            \
    static int g_n##name, g_cap_##name;                                                                             \
    static void name##_add(T *x) {                                                                                  \
        if (g_n##name == g_cap_##name) {                                                                            \
            g_cap_##name = g_cap_##name ? g_cap_##name * 2 : 1024;                                                  \
            g_##name = realloc(g_##name, g_cap_##name * sizeof *g_##name);                                          \
        }                                                                                                           \
        g_##name[g_n##name++] = x;                                                                                  \
        x->slot = g_n##name;                                                                                        \
    }                                                                                                               \
    static void name##_remove(T *x) {                                                                               \
        if (!x->slot) return;                                                                                       \
        T *last = g_##name[--g_n##name];                                                                            \
        g_##name[x->slot - 1] = last;                                                                               \
        last->slot = x->slot;                                                                                       \
        x->slot = 0;                                                                                                \
    }
SLOT_LIST(images, TexBackend, all)           // every image (an in-place reboot destroys them all)
SLOT_LIST(idle, TexBackend, idle)            // images no texture holds
SLOT_LIST(holders, NvnTexture, backend_slot) // textures holding an image

static uint64_t g_kept_bytes;

static void tww_release(TexWW *w);

// Host pixels waiting for the render thread (renderer_upload_rgba). Every free of that pointer takes this lock and
// clears it first: the render thread and a thread dropping the image can otherwise free the same block.
static pthread_mutex_t pending_lock = PTHREAD_MUTEX_INITIALIZER;
static void pending_drop(TexBackend *b) {
    pthread_mutex_lock(&pending_lock);
    void *px = b->pending_rgba;
    b->pending_rgba = NULL;
    pthread_mutex_unlock(&pending_lock);
    free(px);
}

static void free_backend(TexBackend *b) {
    if (b->kept) g_kept_bytes -= b->kept_bytes;
    tww_release(&b->ww);
    keyed_remove(b);
    idle_remove(b);
    images_remove(b);
    destroy_image(b);
    pending_drop(b);
    free(b);
}

// Images the GPU drew have no copy in guest memory, and BOTW makes some of them again later and samples them without
// drawing them again, as on the console, where the texels stay in that memory: the save dialog's 256x144 picture
// (blitted from the final image the first time the dialog opens) came back black when the dialog was opened again.
// Past PARK_FRAMES such an image is kept, with a hash of the guest memory under it, up to KEEP_BUDGET bytes (the oldest
// go first); a texture made there again takes it back if that memory is unchanged (else the CPU reused it: a new image).
// SAVAGEWIND_NO_KEEP_IMAGES=1: freed after PARK_FRAMES, as before.
// Both limits count an image at its size on the console. A target scaled to the window (RS_SCENE, RS_OUT) or to
// Video > Shadow resolution (RS_SHADOW) takes sx x sy times its console bytes, so with plain bytes the window's
// resolution decided what was kept. BOTW lets go of its scene targets while a quick menu is up (weapons, shields,
// runes) and makes them again in the same memory when it closes. At 1080p the scene's depth (1920x1080 D32, 8 MB)
// was kept and taken back. At 4K (3840x2160, 33 MB) it was freed at each opening and made again at each closing,
// and ReShade's depth add-on, when the depth-stencil it uses is destroyed, sleeps 500 ms in that thread: a half-second
// stall at every quick menu, only at 4K. Scaled images over KEEP_MAX_IMAGE bytes are kept only while the video
// memory has room (under VRAM_TRIM_TARGET of the budget).
#define KEEP_MAX_IMAGE (16ull << 20)
#define KEEP_BUDGET (192ull << 20)
static uint64_t hash_full(const uint8_t *p, uint64_t n);
static uint64_t storage_size(const NvnTexture *t);

static uint64_t keep_console_bytes(const TexBackend *b, uint64_t bytes) {
    double area = b->scalable ? (double)b->sx * b->sy : 1;
    return area > 1 ? (uint64_t)(bytes / area) : bytes;
}

static bool keep_ok(TexBackend *b, uint64_t *bytes) {
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_NO_KEEP_IMAGES") != NULL;
    if (off || !b->gpu_owned || !b->image || !b->mem || !b->guest_size || b->key_addr < GUEST_LO || b->key_addr + b->guest_size > GUEST_HI)
        return false;
    VmaAllocationInfo ai;
    vmaGetAllocationInfo(g_vk.vma, b->mem, &ai);
    *bytes = keep_console_bytes(b, ai.size);
    if (*bytes > KEEP_MAX_IMAGE) return false;
    if (ai.size > KEEP_MAX_IMAGE) {  // (scaled past the plain limit: only with room in video memory)
        uint64_t allocated, budget;
        vram_device_local_allocated(&allocated, &budget);
        if (!budget || allocated > (uint64_t)(budget * VRAM_TRIM_TARGET)) return false;
    }
    return true;
}

// At most SAVAGEWIND_TEX_FREE_MAX images freed a frame (64), the oldest first: an area the game lets go of
// released thousands of textures at once, all freed in one frame PARK_FRAMES later (TotK Recomp measured 333-422 ms
// frames from such a sweep on a GTX 1050 Ti, its 166e5a7). SAVAGEWIND_TEX_FREE_MAX=<n> (0: no limit).
static int expire_max = -1;
static void idle_expire(void) {  // (gpu lock held)
    uint64_t now = renderer_present_count(), bytes;
    if (expire_max < 0) {
        const char *e = getenv("SAVAGEWIND_TEX_FREE_MAX");
        expire_max = e ? atoi(e) : 64;
        if (expire_max <= 0) expire_max = 1 << 30;
    }
    int freed = 0, due = 0;
    uint64_t oldest = ~0ull;
    for (int i = 0; i < g_nidle; i++)
        if (!g_idle[i]->kept && now - g_idle[i]->idle_frame > PARK_FRAMES) {
            due++;
            if (g_idle[i]->idle_frame < oldest) oldest = g_idle[i]->idle_frame;
        }
    // (the list's order is not the release order: removals swap the last one in) the frames released in, oldest
    // first, up to the one that brings the count to the limit
    uint64_t upto = now - PARK_FRAMES - 1;
    if (due > expire_max)
        for (uint64_t f = oldest, n = 0; f <= now - PARK_FRAMES - 1; f++) {
            for (int i = 0; i < g_nidle; i++) n += !g_idle[i]->kept && g_idle[i]->idle_frame == f;
            if ((int)n >= expire_max) { upto = f; break; }
        }
    for (int i = g_nidle - 1; i >= 0; i--) {
        TexBackend *b = g_idle[i];
        if (b->kept || now - b->idle_frame <= PARK_FRAMES || b->idle_frame > upto || freed >= expire_max) continue;
        freed++;
        if (!keep_ok(b, &bytes)) { free_backend(b); continue; }
        b->kept = true;
        b->kept_bytes = bytes;
        b->kept_hash = hash_full((const uint8_t *)(uintptr_t)b->key_addr, b->guest_size);
        g_kept_bytes += bytes;
    }
    while (g_kept_bytes > KEEP_BUDGET) {
        // Evict up to 32 oldest kept entries per scan of g_idle to avoid O(N^2) scans during area transitions.
        TexBackend *batch[32];
        int nb = 0;
        for (int i = 0; i < g_nidle; i++) {
            TexBackend *t = g_idle[i];
            if (!t->kept) continue;
            if (nb == 32 && t->idle_frame >= batch[31]->idle_frame) continue;
            int pos = nb < 32 ? nb++ : 31;
            while (pos > 0 && batch[pos - 1]->idle_frame > t->idle_frame) {
                batch[pos] = batch[pos - 1];
                pos--;
            }
            batch[pos] = t;
        }
        if (!nb) break;
        for (int i = 0; i < nb && g_kept_bytes > KEEP_BUDGET; i++) free_backend(batch[i]);
    }
    static uint64_t last_log;
    if (due > expire_max && now - last_log > 600) {
        last_log = now;
        LOG("[tex] frame %llu: %d released images due, %d let go this frame (SAVAGEWIND_TEX_FREE_MAX)\n",
            (unsigned long long)now, due, freed);
    }
}

static void release_backend(NvnTexture *t) {  // (gpu lock held)
    TexBackend *b = t->backend;
    if (!b) return;
    holders_remove(t);
    t->backend = NULL;
    if (--b->refs > 0) return;
    tex_track_drop(b);  // (opt tex_track: the game may use that memory for anything now, a file read too)
    if (!b->key_addr || !b->image) { free_backend(b); return; }
    b->guest_size = storage_size(t);
    b->idle_frame = renderer_present_count();
    idle_add(b);
}

// Zombies: finalized textures that still got an image (sampled through an old pool entry or a copy). Nothing will
// finalize them again, so they let it go once unused for a few frames (BOTW's main menu, cycling its artwork, ran the
// GPU out of memory without this).
static NvnTexture **g_zombies;
static int g_nzombies, g_cap_zombies;

static void zombies_expire(void) {  // (gpu lock held)
    uint64_t now = renderer_present_count();
    int k = 0;
    for (int i = 0; i < g_nzombies; i++) {
        NvnTexture *t = g_zombies[i];
        TexBackend *b = t->backend;
        if (!b) continue;
        if (now - b->used_frame > PARK_FRAMES) release_backend(t);
        else g_zombies[k++] = t;
    }
    g_nzombies = k;
}

// ---- over the video memory budget (#332: an MX350's 2 GB filled up after half an hour of play, the driver moved
// memory out to system RAM, a pass sampling it took seconds and Windows reset the GPU). Images the GPU never drew
// into are a copy of guest memory: past VT_MIN_AGE frames unasked for, the oldest are let go, until VMA's allocations
// in video memory are under VT_TARGET of the budget, at most VT_MAX_BYTES a check (re-uploads cost the render
// thread). The next texture that asks for one makes it again and uploads it (tex_backend). Freed room in VMA's blocks
// takes the game's next images, so the blocks stop growing past the budget. SAVAGEWIND_VRAM_TRIM=0: off;
// SAVAGEWIND_VRAM_BUDGET_MB=<n>: a smaller budget (vram.c), to try it on a big card.
#define VT_EVERY 30
#define VT_MIN_AGE 240
#define VT_TARGET VRAM_TRIM_TARGET
#define VT_MAX_BYTES (128ull << 20)
static uint64_t vt_evicted, vt_evicted_bytes, vt_back;

static bool vt_evictable(const TexBackend *b, uint64_t now) {
    return b->refs > 0 && b->image && b->mem && !b->gpu_owned && !b->evicted && !b->pending_rgba && !b->glyph_gen && !b->block &&
           !b->bc4_cpu && !b->gpu_bc4 && !b->kept && b->samples <= 1 && now - b->seen_frame > VT_MIN_AGE;
}

static int vt_older(const void *x, const void *y) {
    const TexBackend *a = *(TexBackend *const *)x, *b = *(TexBackend *const *)y;
    return a->seen_frame < b->seen_frame ? -1 : a->seen_frame > b->seen_frame;
}

static void vram_trim(void) {  // (gpu lock held; once a frame from tex_backend)
    static int off = -1;
    if (off < 0) off = getenv("SAVAGEWIND_VRAM_TRIM") && !atoi(getenv("SAVAGEWIND_VRAM_TRIM"));
    uint64_t now = renderer_present_count();
    if (off || now % VT_EVERY) return;
    // Either count: the budget is of VMA's blocks (usage), which hold free room between images let go (VMA gives a block
    // back only once it is empty); room freed there takes the next images instead of a new block.
    uint64_t allocated, budget, usage;
    vram_device_local_allocated(&allocated, &budget);
    vram_device_local(&usage, NULL, NULL);
    uint64_t target = (uint64_t)(budget * VT_TARGET), held = usage > allocated ? usage : allocated;
    if (!budget || held <= target) return;
    // (sparse heap) what the GPU no longer uses of the game's heap first: it counts in usage, and nothing is uploaded again
    held -= vk_gmem_sparse_trim(held - target < VT_MAX_BYTES ? held - target : VT_MAX_BYTES);
    if (held <= target) return;
    static TexBackend **cand;
    static int cap;
    int n = 0;
    uint64_t gpu_bytes = 0, cpu_bytes = 0, old_bytes = 0;  // (the log: what the images take, by kind)
    for (int i = 0; i < g_nimages; i++) {
        TexBackend *b = g_images[i];
        uint64_t sz = b->mem_bytes > 0 ? (uint64_t)b->mem_bytes : 0;
        if (b->gpu_owned) gpu_bytes += sz;
        else cpu_bytes += sz;
        if (!vt_evictable(b, now)) continue;
        old_bytes += sz;
        if (n == cap) { cap = cap ? cap * 2 : 1024; cand = realloc(cand, cap * sizeof *cand); }
        cand[n++] = b;
    }
    qsort(cand, n, sizeof *cand, vt_older);
    uint64_t freed = 0, need = held - target;
    int k = 0;
    for (; k < n && freed < need && freed < VT_MAX_BYTES; k++) {
        TexBackend *b = cand[k];
        VmaAllocationInfo ai;
        vmaGetAllocationInfo(g_vk.vma, b->mem, &ai);
        destroy_image(b);
        b->evicted = true;
        b->uploaded = false;
        freed += ai.size;
    }
    vt_evicted += k;
    vt_evicted_bytes += freed;
    static uint64_t last_log;
    if (k && (now - last_log > 600 || !last_log)) {
        last_log = now;
        LOG("[vram] frame %llu: %llu MB in blocks, %llu MB allocated, of %llu MB budget (images the GPU draws %llu MB, from guest memory %llu MB, "
            "%llu MB of them unused for %d+ frames; the rest buffers and the heap copy): %d images (%llu MB) let go; %llu let "
            "go so far (%llu MB), %llu made again\n", (unsigned long long)now, (unsigned long long)(usage >> 20),
            (unsigned long long)(allocated >> 20), (unsigned long long)(budget >> 20), (unsigned long long)(gpu_bytes >> 20), (unsigned long long)(cpu_bytes >> 20),
            (unsigned long long)(old_bytes >> 20), VT_MIN_AGE, k, (unsigned long long)(freed >> 20),
            (unsigned long long)vt_evicted, (unsigned long long)(vt_evicted_bytes >> 20), (unsigned long long)vt_back);
    }
}

// The output's size or shape changed: a target made again at its new scale. Its picture is kept (level 0, filtered; at
// another shape its middle, so it isn't stretched): the game draws some of them once and shows them for long, as the
// blurred world behind the inventory, which was black until the inventory was opened again (#1849).
static void rs_remake(NvnTexture *t, TexBackend *b) {
    TexBackend old = *b;
    bool keep = b->image && b->gpu_owned && b->aspect == VK_IMAGE_ASPECT_COLOR_BIT && b->samples == 1 && b->depth == 1 &&
                b->base_type != VK_IMAGE_VIEW_TYPE_3D && !b->hdr_upgraded &&
                format_supports(b->format, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                               VK_FORMAT_FEATURE_BLIT_DST_BIT);
    destroy_image(b);  // (the old image goes once the submitted work is done: still there for the copy)
    create_image(t, b);
    if (!keep || !b->image || b->format != old.format || b->layers != old.layers) return;
    float w = (float)old.width, h = (float)old.height, a = (float)b->width / (float)b->height;
    if (w > h * a) w = h * a;
    else h = w / a;
    int32_t x = (int32_t)(((float)old.width - w) / 2), y = (int32_t)(((float)old.height - h) / 2);
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, b->layers},
                      .srcOffsets = {{x, y, 0}, {(int32_t)old.width - x, (int32_t)old.height - y, 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, b->layers},
                      .dstOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}}};
    VkCommandBuffer cb = vk_upload_cmd();
    vk_full_barrier(cb);
    rec_CmdBlitImage(cb, old.image, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    vk_full_barrier(cb);
}

static TexBackend *tex_backend(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (b) {
        b->seen_frame = renderer_present_count();
        if (b->evicted) {  // (vram_trim) made again; vk_tex uploads it (uploaded false)
            b->evicted = false;
            create_image(t, b);
            vt_back++;
        }
        if (t->finalized) b->used_frame = renderer_present_count();
        if (rs_stale(t, b)) {  // output resolution changed, or the HUD's opacity wanted in it: reallocate
            rs_remake(t, b);
        }
        return b;
    }
    static uint64_t expired_at = ~0ull;  // the lists run to thousands in the open world: once a frame is enough
    if (expired_at != renderer_present_count()) {
        expired_at = renderer_present_count();
        vk_collect_dead();
        zombies_expire();
        idle_expire();
        vram_trim();
    }
    b = t->addr ? keyed_find(t) : NULL;
    if (b && b->kept) {  // (idle_expire) its contents, unless the CPU wrote that memory meanwhile
        bool same = b->guest_size == storage_size(t) && hash_full((const uint8_t *)(uintptr_t)b->key_addr, b->guest_size) == b->kept_hash;
        static int nlog = -1;
        if (nlog < 0) nlog = getenv("SAVAGEWIND_LOG_KEPT") ? 20 : 0;
        if (nlog > 0) {
            nlog--;
            LOG("[vk] kept image of #%llu %ux%u fmt %#x at %llx %s after %llu frames\n", (unsigned long long)t->debug_id, t->width,
                t->height, t->format, (unsigned long long)t->addr, same ? "taken back" : "dropped (memory changed)",
                (unsigned long long)(renderer_present_count() - b->idle_frame));
        }
        g_kept_bytes -= b->kept_bytes;
        b->kept = false;
        if (!same) { free_backend(b); b = NULL; }
    }
    if (b && rs_stale(t, b)) rs_remake(t, b);
    if (!b) {
        b = calloc(1, sizeof *b);
        b->rs_group = tex_scale_group(t);
        create_image(t, b);
        images_add(b);
        if (t->addr) keyed_add(b, t);
    }
    idle_remove(b);
    b->seen_frame = renderer_present_count();
    b->refs++;
    t->backend = b;
    holders_add(t);
    if (t->finalized) {
        b->used_frame = renderer_present_count();
        if (g_nzombies == g_cap_zombies) {
            g_cap_zombies = g_cap_zombies ? g_cap_zombies * 2 : 64;
            g_zombies = realloc(g_zombies, g_cap_zombies * sizeof *g_zombies);
        }
        g_zombies[g_nzombies++] = t;
    }
    return b;
}

void backend_texture_destroyed(NvnTexture *t) {
    gpu_lock();
    extern void vk_display_forget(const NvnTexture *t);  // (exec.c: the last display image drawn into)
    vk_display_forget(t);
    release_backend(t);
    gpu_unlock();
}

// Reboot (device.c backend_reset; GPU idle): every game texture and its views go.
void vk_textures_reset(void) {
    int n = g_nimages;
    while (g_nholders > 0) release_backend(g_holders[g_nholders - 1]);
    while (g_nimages > 0) free_backend(g_images[g_nimages - 1]);
    g_nzombies = 0;
    vk_collect_dead();
    tex_track_reset();  // (opt tex_track: no page read-only, before the heap is mapped anew)
    LOG("[vk] reboot: %d images released\n", n);
}

// ================================================================== uploads (same change detection as metal.m)
#define FULL_HASH_BUDGET (4u << 20)  // bytes of the 120-frame whole hashes a frame
static uint64_t full_hash_budget, full_hash_budget_frame;

// Four independent lanes (one serial multiply chain ran at ~1.5 bytes/cycle; dynamic textures are hashed every
// frame). Values are only compared within a run.
static uint64_t hash_full(const uint8_t *p, uint64_t n) {
    uint64_t h0 = 0x9E3779B97F4A7C15ull ^ n, h1 = 0xC2B2AE3D27D4EB4Full, h2 = 0x165667B19E3779F9ull, h3 = 0x27D4EB2F165667C5ull;
    uint64_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t v[4];
        memcpy(v, p + i, 32);
        h0 = (h0 ^ v[0]) * 0x100000001B3ull; h0 ^= h0 >> 29;
        h1 = (h1 ^ v[1]) * 0x100000001B3ull; h1 ^= h1 >> 29;
        h2 = (h2 ^ v[2]) * 0x100000001B3ull; h2 ^= h2 >> 29;
        h3 = (h3 ^ v[3]) * 0x100000001B3ull; h3 ^= h3 >> 29;
    }
    uint64_t h = h0 ^ (h1 * 0x9E3779B97F4A7C15ull) ^ (h2 * 0xC2B2AE3D27D4EB4Full) ^ (h3 * 0x165667B19E3779F9ull);
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ^ (h >> 31);
}

// 8 bytes at each of up to 2048 places (a byte at each of 4096 was a cache miss per byte: ~50 textures a frame are
// sampled in the open world).
static uint64_t fnv_sample(const uint8_t *p, uint64_t n) {
    uint64_t h = 1469598103934665603ull;
    uint64_t words = n / 8, step = words > 2048 ? words / 2048 : 1;
    if (OPT_ON(TEX_SAMPLE_LANES)) {
        // The same words, in four lanes: one chain's 2048 dependent multiplies were most of the cost (~10k cycles a
        // texture, ~50 textures a frame), with the samples' cache misses waiting behind them. Values are only
        // compared with earlier ones of this run. (A switch of the OPT mid-run: each texture uploads once more.)
        uint64_t h0 = h ^ n, h1 = 0xC2B2AE3D27D4EB4Full, h2 = 0x165667B19E3779F9ull, h3 = 0x27D4EB2F165667C5ull, i = 0;
        for (; i + 3 * step < words; i += 4 * step) {
            uint64_t w0, w1, w2, w3;
            memcpy(&w0, p + i * 8, 8); memcpy(&w1, p + (i + step) * 8, 8);
            memcpy(&w2, p + (i + 2 * step) * 8, 8); memcpy(&w3, p + (i + 3 * step) * 8, 8);
            h0 = (h0 ^ w0) * 1099511628211ull; h0 ^= h0 >> 29;
            h1 = (h1 ^ w1) * 1099511628211ull; h1 ^= h1 >> 29;
            h2 = (h2 ^ w2) * 1099511628211ull; h2 ^= h2 >> 29;
            h3 = (h3 ^ w3) * 1099511628211ull; h3 ^= h3 >> 29;
        }
        for (; i < words; i += step) { uint64_t w; memcpy(&w, p + i * 8, 8); h0 = (h0 ^ w) * 1099511628211ull; h0 ^= h0 >> 29; }
        h = h0 ^ (h1 * 0x9E3779B97F4A7C15ull) ^ (h2 * 0xC2B2AE3D27D4EB4Full) ^ (h3 * 0x165667B19E3779F9ull);
        for (uint64_t j = words * 8; j < n; j++) { h ^= p[j]; h *= 1099511628211ull; }
        return h ^ n ^ 0x5851F42D4C957F2Dull;  // (never equal to the one-lane value of the same bytes by construction)
    }
    for (uint64_t i = 0; i < words; i += step) { uint64_t w; memcpy(&w, p + i * 8, 8); h = (h ^ w) * 1099511628211ull; h ^= h >> 29; }
    for (uint64_t i = words * 8; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h ^ n;
}

// TWW-BEGIN
// ---- change detection from the write watch (SAVAGEWIND_VK_CPU_OPTS bit 32)
// A texture whose storage holds whole 4K pages is not sampled every 8th frame and hashed in full every 120th: Windows says
// whether any of those pages was written since the texture last read them (plat_any_written, ~0.6 us), and only then is
// it hashed in full (exact, so it also finds what a sample missed). Windows keeps one flag per page and a query that
// resets it clears it for whoever asks next, so the flags are shared with care (all of it runs under the GPU lock):
//  - a texture owns its whole pages alone (tww_claim); one whose pages are another's keeps the sampled hashes;
//  - the heap copy (exec.c) resets the flags of every page its spans hold, textures' included, and hands those pages
//    over (vk_tex_pages_written -> tww_dirty), which a texture reads with the flags;
//  - a texture never resets a page that holds geometry (vk_heap_geometry_any): those flags are the heap copy's;
//  - the partial pages at either end of the storage may be a neighbor's: those bytes are hashed at every check.
// The order that matters: its pages' flags are reset before the storage is read, so a write after the read shows again.
#define TWW_PAGES ((GUEST_HI - GUEST_LO) >> 12)
#define TWW_MIN_PAGES 4      // fewer whole pages: hashing them is as cheap as asking
#define TWW_MIN_PAGES_DYN 16
#define TWW_MAX_PAGES 4096   // (the page list's size; a larger texture is hashed as before)

static uint64_t *tww_dirty;  // a bit per guest page: its flag was reset by the heap copy since a texture last looked
static uint32_t *tww_claim;  // the TexWW token of the texture holding each page, 0: none
static pthread_mutex_t tww_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t tww_token_next;
static uint64_t tww_pagebuf[TWW_MAX_PAGES + 1];
static uint64_t tww_stat_skip, tww_stat_written, tww_stat_missed, tww_stat_armed, tww_stat_refused;

void vk_tex_ww_stats(uint64_t out[5]) {
    out[0] = tww_stat_skip, out[1] = tww_stat_written, out[2] = tww_stat_missed, out[3] = tww_stat_armed, out[4] = tww_stat_refused;
}

static void tww_dirty_set(uint64_t page) {
    uint64_t *d = __atomic_load_n(&tww_dirty, __ATOMIC_ACQUIRE);
    if (d && page < TWW_PAGES) __atomic_fetch_or(&d[page >> 6], 1ull << (page & 63), __ATOMIC_RELAXED);
}

void vk_tex_pages_written(const uint64_t *pages, long n) {
    if (!__atomic_load_n(&tww_dirty, __ATOMIC_ACQUIRE)) return;
    for (long i = 0; i < n; i++)
        if (pages[i] >= GUEST_LO && pages[i] < GUEST_HI) tww_dirty_set((pages[i] - GUEST_LO) >> 12);
}

void vk_tex_range_written(uint64_t addr, uint64_t size) {
    if (!size || !__atomic_load_n(&tww_dirty, __ATOMIC_ACQUIRE)) return;
    uint64_t lo = addr < GUEST_LO ? GUEST_LO : addr, hi = addr + size > GUEST_HI ? GUEST_HI : addr + size;
    for (uint64_t p = lo < hi ? (lo - GUEST_LO) >> 12 : 1, e = lo < hi ? (hi - 1 - GUEST_LO) >> 12 : 0; p <= e; p++) tww_dirty_set(p);
}

static uint64_t tww_word_mask(uint64_t p, uint64_t e, uint64_t *take) {
    uint64_t t = 64 - (p & 63);
    if (t > e - p) t = e - p;
    *take = t;
    return (t == 64 ? ~0ull : (1ull << t) - 1) << (p & 63);
}

static bool tww_dirty_any(uint64_t first, uint64_t n) {
    uint64_t *d = __atomic_load_n(&tww_dirty, __ATOMIC_ACQUIRE);
    if (!d) return false;
    for (uint64_t p = first, e = first + n, take; p < e; p += take)
        if (__atomic_load_n(&d[p >> 6], __ATOMIC_RELAXED) & tww_word_mask(p, e, &take)) return true;
    return false;
}

static void tww_dirty_clear(uint64_t first, uint64_t n) {
    uint64_t *d = __atomic_load_n(&tww_dirty, __ATOMIC_ACQUIRE);
    if (!d) return;
    for (uint64_t p = first, e = first + n, take; p < e; p += take)
        __atomic_fetch_and(&d[p >> 6], ~tww_word_mask(p, e, &take), __ATOMIC_RELAXED);
}

// The whole pages inside [addr, addr + total): their first page (from GUEST_LO) and count
static bool tww_range(uint64_t addr, uint64_t total, uint64_t *first, uint64_t *n) {
    uint64_t lo = (addr + 4095) & ~4095ull, hi = (addr + total) & ~4095ull;
    if (addr < GUEST_LO || addr + total > GUEST_HI || hi <= lo) return false;
    *first = (lo - GUEST_LO) >> 12;
    *n = (hi - lo) >> 12;
    return true;
}

// Hash of the bytes before the first whole page and after the last (under 8 KB)
static uint64_t tww_edge(const uint8_t *mem, uint64_t addr, uint64_t total, uint64_t lo, uint64_t hi) {
    return hash_full(mem, lo - addr) ^ (hash_full(mem + (hi - addr), addr + total - hi) * 0x9E3779B97F4A7C15ull);
}

static void tww_release_locked(TexWW *w) {
    if (!w->token) return;
    for (uint64_t p = w->page0, e = w->page0 + w->npages; p < e; p++)
        if (tww_claim[p] == w->token) tww_claim[p] = 0;
    w->token = 0;
}

static void tww_release(TexWW *w) {
    if (!w->token) return;
    pthread_mutex_lock(&tww_lock);
    tww_release_locked(w);
    pthread_mutex_unlock(&tww_lock);
}

// Takes the texture's whole pages for the watch and resets their flags. To be called just before its storage is read in
// full, which is what the flags are then relative to. False: not armed (too small or large, a page is another's or holds
// geometry, no write watch): the texture is checked as before.
static bool tww_arm(TexWW *w, const uint8_t *mem, uint64_t addr, uint64_t total, bool dynamic, uint64_t frame) {
    uint64_t first, n;
    if (!tww_range(addr, total, &first, &n) || n < (dynamic ? TWW_MIN_PAGES_DYN : TWW_MIN_PAGES) || n > TWW_MAX_PAGES) {
        tww_release(w);
        return false;
    }
    if (frame < w->retry) return false;
    pthread_mutex_lock(&tww_lock);
    if (!tww_claim) {
        uint32_t *c = calloc(TWW_PAGES, sizeof *c);
        uint64_t *d = calloc((TWW_PAGES + 63) / 64, sizeof *d);
        if (!c || !d) { free(c), free(d); pthread_mutex_unlock(&tww_lock); w->retry = frame + 600; return false; }
        tww_claim = c;
        __atomic_store_n(&tww_dirty, d, __ATOMIC_RELEASE);
    }
    if (w->token && (w->page0 != first || w->npages != n)) tww_release_locked(w);
    if (!w->token) {
        for (uint64_t p = first; p < first + n; p++)
            if (tww_claim[p]) { w->retry = frame + 120; tww_stat_refused++; pthread_mutex_unlock(&tww_lock); return false; }
        if (++tww_token_next == 0) ++tww_token_next;
        w->token = tww_token_next;
        w->page0 = first, w->npages = (uint32_t)n;
        for (uint64_t p = first; p < first + n; p++) tww_claim[p] = w->token;
    }
    uint64_t lo = GUEST_LO + (first << 12), hi = lo + (n << 12);
    if (vk_heap_geometry_any(lo, hi) || plat_written_pages(lo, hi - lo, tww_pagebuf, TWW_MAX_PAGES + 1) < 0) {
        tww_release_locked(w);
        w->retry = frame + 600;
        tww_stat_refused++;
        pthread_mutex_unlock(&tww_lock);
        return false;
    }
    tww_dirty_clear(first, n);  // (after the reset: a page the heap copy reset before it is in the read that follows)
    w->addr = addr, w->total = total;
    w->edge = tww_edge(mem, addr, total, lo, hi);
    tww_stat_armed++;
    pthread_mutex_unlock(&tww_lock);
    return true;
}

// 0: nothing in the storage was written since tww_arm; 1: something may have been; -1: not armed
static int tww_check(TexWW *w, const uint8_t *mem, uint64_t addr, uint64_t total) {
    if (!w->token) return -1;
    if (w->addr != addr || w->total != total) { tww_release(w); return -1; }
    uint64_t lo = GUEST_LO + (w->page0 << 12), hi = lo + ((uint64_t)w->npages << 12);
    int r = plat_any_written(lo, hi - lo);
    if (r < 0) { tww_release(w); return -1; }
    if (r > 0 || tww_dirty_any(w->page0, w->npages)) return 1;
    return tww_edge(mem, addr, total, lo, hi) != w->edge;
}
// TWW-END

static void upload_scaled(VkCommandBuffer cb, TexBackend *b, VkSpan s, VkBufferImageCopy rg, uint32_t gw, uint32_t gh);

static void upload_pending(TexBackend *b) {
    b->no_r8dcc = true;  // (opt r8_dcc: the host's pixels in it)
    pthread_mutex_lock(&pending_lock);
    void *px = b->pending_rgba;
    uint32_t w = b->pending_w, h = b->pending_h, stride = b->pending_stride;
    b->pending_rgba = NULL;
    pthread_mutex_unlock(&pending_lock);
    if (!px) return;
    vk_tex_wrote(b);
    bool scaled = b->scalable && (w != b->width || h != b->height);
    if (!scaled && w > b->width) w = b->width;
    if (!scaled && h > b->height) h = b->height;
    VkSpan s = vk_transient_copy(px, (uint64_t)stride * h, 16);
    free(px);
    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = stride / 4,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    VkCommandBuffer cb = vk_upload_cmd();
    if (scaled) { upload_scaled(cb, b, s, rg, w, h); return; }
    vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
}

uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
static void upload_levels(NvnTexture *t, TexBackend *b, uint32_t level_mask);

// Bytes of guest storage the texels occupy: rows at the stride for pitch textures, else the block-linear size.
static uint64_t storage_size(const NvnTexture *t) {
    if (nvn_texture_flags_pitch(t->flags) && t->stride && t->target != 2)
        return t->stride * (t->layout.height ? t->layout.height : 1) * (t->layout.layers ? t->layout.layers : 1);
    return tegra_total_size(&t->layout);
}

// Whether the texture's storage is readable guest memory (a virtual pool may have been mapped since it was made).
static bool storage_readable(NvnTexture *t, uint64_t total) {
    if (t->addr < GUEST_LO && t->pool && t->pool->storage) t->addr = t->pool->storage + t->pool_offset;
    return t->addr >= GUEST_LO && t->addr + total <= GUEST_HI;
}

// written: nvnTextureWriteTexels changed the texels (checked now, and that change does not make the texture dynamic)
static void upload_texture(NvnTexture *t, TexBackend *b, bool written) {
    if (!t->addr || t->target == 10) return;
    uint64_t frame = vk_frame_counter();
    if (!written && b->uploaded && b->checked_frame == frame) return;
    if (!written && b->uploaded && !b->dynamic && ((frame + ((uintptr_t)b >> 6)) & 7)) return;
    const FormatInfo *fi = t->layout.fmt;
    if (!fi || !fi->bpb) return;
    uint64_t total = storage_size(t);
    if (!storage_readable(t, total)) {  // storage outside guest memory: nothing to read
        static int logged;
        if (logged++ < 8)
            LOG("[vk] texture %llx (%ux%u fmt %u, %llu bytes) has storage %llx outside guest memory (pool %llx: %llx+%llx, "
                "offset %llx)\n", (unsigned long long)t->debug_id, t->width, t->height, t->format,
                (unsigned long long)total, (unsigned long long)t->addr, (unsigned long long)(uintptr_t)t->pool,
                (unsigned long long)(t->pool ? t->pool->storage : 0), (unsigned long long)(t->pool ? t->pool->size : 0),
                (unsigned long long)t->pool_offset);
        b->checked_frame = frame;
        return;
    }
    b->checked_frame = frame;
    prof_tex_checks++;
    SW_TALLY("tex/checks");
    if (t->flags & 0x10) b->dynamic = true;
    if (full_hash_budget_frame != frame) { full_hash_budget_frame = frame; full_hash_budget = FULL_HASH_BUDGET; }
    const uint8_t *mem = (const uint8_t *)(uintptr_t)t->addr;
    static int always_full = -1;
    if (always_full < 0) always_full = getenv("SAVAGEWIND_TEX_FULLHASH") ? 1 : 0;
    bool full = b->dynamic || !b->uploaded || always_full;
    // (opt tex_track) a static texture whose whole pages are kept read-only (textrack.c): not written since its last
    // check, no hash at all (its partial end pages only); written, hashed whole (protected again first). One without is
    // sampled as before, and protected at its next whole hash - but not when its sample changed (it is being written:
    // dynamic from now on, most likely).
    int tk = TT_OFF;
    if (OPT_ON(TEX_TRACK) && !always_full) {
        tk = full ? TT_SAMPLE : tex_track_check(b, t->addr, total);
        if (tk == TT_SKIP) { SW_TALLY("tex/unwritten"); return; }
        if (tk == TT_FULL) full = true;
    }
    static int ww_state = -1, ww_validate;  // (the write watch is there, and the check is verified by a hash)
    if (ww_state < 0) {
        ww_state = plat_any_written(GUEST_LO, 4096) >= 0;
        ww_validate = getenv("SAVAGEWIND_TEX_WW_VALIDATE") != NULL;
    }
    // (cpuopts bit 32, Beta 1's write watch: Windows only today, plat_any_written is -1 elsewhere. Where opt tex_track
    // acts (Linux) it is the check instead, so no texture is both protected and watched, nor skipped twice)
    bool ww = ww_state && !always_full && !(TT_HERE && tk != TT_OFF) && (vk_cpu_opts() & 32);
    if (ww && !written && b->uploaded) {
        int st = tww_check(&b->ww, mem, t->addr, total);
        if (st == 0) {
            if (!ww_validate || hash_full(mem, total) == b->data_hash) { tww_stat_skip++; SW_TALLY("tex/ww unchanged"); return; }
            static int logged;  // (a write the watch missed: this texture keeps the hashes from now on)
            if (logged++ < 8) LOG("[vk] texture %llx: write watch missed a change (%llu bytes at %llx)\n", (unsigned long long)t->debug_id,
                                  (unsigned long long)total, (unsigned long long)t->addr);
            tww_stat_missed++;
            tww_release(&b->ww);
            b->ww.retry = ~0ull;
            full = true;
        } else if (st > 0) {
            tww_stat_written++;
            SW_TALLY("tex/ww written");
            full = true;
        }
    }
    if (!full && frame - b->full_frame >= 120 && full_hash_budget >= total) { full = true; full_hash_budget -= total; }
    // (opt tex_track) one over that budget, never hashed whole by it: one every 8 frames is, to be protected
    else if (tk == TT_SAMPLE && !full && total > FULL_HASH_BUDGET && frame - b->full_frame >= 120 && tex_track_wants(b, t, total))
        full = true;
    bool sampled = !full;
    if (!full) {
        prof_tex_samples++;
        SW_TALLY("tex/sampled");
        uint64_t sh = fnv_sample(mem, total);
        if (sh == b->sample_hash) return;
    }
    prof_tex_full++; prof_tex_full_bytes += total; if (b->dynamic) prof_tex_dyn++;
    if (b->dynamic) SW_TALLY("tex/full hash (dynamic)");
    else SW_TALLY("tex/full hash");
    SW_COUNT("tex full hash bytes", total);
    if (b->track || (tk != TT_OFF && (!sampled || written))) tex_track_full(b, t, t->addr, total);  // (protect, then hash)
    bool armed = ww && tww_arm(&b->ww, mem, t->addr, total, b->dynamic, frame);  // (before the storage is read in full)
    uint64_t h = hash_full(mem, total);
    b->full_frame = frame;
    if (!armed) b->sample_hash = fnv_sample(mem, total);
    if (b->uploaded && h == b->data_hash) return;
    if (b->uploaded && h != b->data_hash && !written) b->dynamic = true;
    b->data_hash = h;
    b->uploaded = true;
    b->no_r8dcc = true;  // (opt r8_dcc: guest memory in it)
    perfcount_add(PC_TEX_BYTES, total);
    {   // (debugging) SAVAGEWIND_DUMP_RAW=<w>x<h>x<nvn format hex>: the guest storage of such textures as uploaded
        static const char *e = (const char *)1;
        if (e == (const char *)1) e = getenv("SAVAGEWIND_DUMP_RAW");
        unsigned w, hh, f;
        if (e && sscanf(e, "%ux%ux%x", &w, &hh, &f) == 3 && t->width == w && t->height == hh && t->format == f) {
            static int n;
            char path[160];
            snprintf(path, sizeof path, "build/raw_%llu_%u_%ux%u_f%x_l%u_d%u_lv%u_bh%u.bin", (unsigned long long)t->debug_id, n++,
                     t->width, t->height, t->format, t->layout.layers, t->layout.depth, t->layout.levels, t->layout.block_height_log2);
            FILE *fp = n <= 8 ? fopen(path, "wb") : NULL;
            if (fp) {
                fwrite(mem, 1, total, fp);
                fclose(fp);
                LOG("[vk] texture #%llu flags %#x stride %llu storage saved as %s\n", (unsigned long long)t->debug_id, t->flags,
                    (unsigned long long)t->stride, path);
            }
        }
    }
    upload_levels(t, b, ~0u);
}

// Guest texels for a scaled image (the CPU filled a render target: the title screen's save pictures): they go into a
// guest-size image of their own, then a filtered blit brings them to the allocation's size.
static void upload_scaled(VkCommandBuffer cb, TexBackend *b, VkSpan s, VkBufferImageCopy rg, uint32_t gw, uint32_t gh) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                            .extent = {gw, gh, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage img;
    VmaAllocation mem;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL) != VK_SUCCESS) return;
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    uint32_t lv = rg.imageSubresource.mipLevel, layer = rg.imageSubresource.baseArrayLayer;
    rg.imageSubresource.mipLevel = 0;
    rg.imageSubresource.baseArrayLayer = 0;
    rg.imageExtent = (VkExtent3D){gw, gh, 1};
    rec_CmdCopyBufferToImage(cb, s.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    vk_full_barrier(cb);
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)gw, (int32_t)gh, 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
                      .dstOffsets = {{0, 0, 0}, {(int32_t)level_w(b, lv), (int32_t)level_h(b, lv), 1}}};
    bool lin = format_supports(b->format, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
    rec_CmdBlitImage(cb, img, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    vk_defer_image(img, mem);
}

// (debugging) SAVAGEWIND_DEBUG_MIP_COLOURS=1: every level of a mipmapped texture the CPU fills is one solid colour, by
// level (0 red, 1 green, 2 blue, 3 yellow, 4 magenta, 5 cyan, 6 white, 7 and smaller grey), so a screenshot shows which
// level each surface samples. BC1-BC5 and 4-byte formats (RGBA8 and the like); others stay as they are.
static void debug_mip_colour(uint8_t *p, uint32_t nvn_fmt, uint32_t bpb, uint64_t nblocks, uint32_t lv) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_DEBUG_MIP_COLOURS") != NULL;
    if (!on) return;
    static const uint8_t rgb[8][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}, {255, 0, 255}, {0, 255, 255},
                                      {255, 255, 255}, {128, 128, 128}};
    const uint8_t *c = rgb[lv < 7 ? lv : 7];
    uint16_t c565 = (uint16_t)((c[0] >> 3) << 11 | (c[1] >> 2) << 5 | (c[2] >> 3));
    uint8_t blk[16] = {0}, bc1[8] = {(uint8_t)c565, (uint8_t)(c565 >> 8), (uint8_t)c565, (uint8_t)(c565 >> 8), 0, 0, 0, 0};
    VkFormat vf = fmt_of(nvn_fmt).vf;
    switch (vf) {
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: memcpy(blk, bc1, 8); break;
    case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: memset(blk, 0xFF, 8); memcpy(blk + 8, bc1, 8); break;
    case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK: blk[0] = blk[1] = 255; memcpy(blk + 8, bc1, 8); break;
    case VK_FORMAT_BC4_UNORM_BLOCK: blk[0] = blk[1] = c[0]; break;
    case VK_FORMAT_BC5_UNORM_BLOCK: blk[0] = blk[1] = c[0]; blk[8] = blk[9] = c[1]; break;
    default:
        if (bpb != 4 || is_bc_or_astc(vf)) return;
        blk[0] = c[0]; blk[1] = c[1]; blk[2] = c[2]; blk[3] = 255;
    }
    for (uint64_t i = 0; i < nblocks; i++) memcpy(p + i * bpb, blk, bpb);
}

// One channel of BC4 blocks (blocks of `stride` bytes, the channel's 8 at `at`) -> tightly packed R8 texels
static void bc4_channel(const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t stride, uint32_t at, uint8_t *out) {
    uint32_t pw = wb * 4;
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            const uint8_t *k = blocks + ((uint64_t)by * wb + bx) * stride + at;
            uint8_t *o = out + (uint64_t)by * 4 * pw + bx * 4;
            uint64_t bits = 0;
            for (int i = 0; i < 6; i++) bits |= (uint64_t)k[2 + i] << (8 * i);
            if (!bits) {  // (one value: most of a sheet is empty)
                for (int y = 0; y < 4; y++) memset(o + (uint64_t)y * pw, k[0], 4);
                continue;
            }
            int e0 = k[0], e1 = k[1], pal[8] = {e0, e1};
            if (e0 > e1) for (int i = 1; i < 7; i++) pal[i + 1] = ((7 - i) * e0 + i * e1 + 3) / 7;
            else {
                for (int i = 1; i < 5; i++) pal[i + 1] = ((5 - i) * e0 + i * e1 + 2) / 5;
                pal[6] = 0;
                pal[7] = 255;
            }
            for (int y = 0; y < 4; y++, bits >>= 12) {
                uint8_t row[4] = {(uint8_t)pal[bits & 7], (uint8_t)pal[bits >> 3 & 7], (uint8_t)pal[bits >> 6 & 7], (uint8_t)pal[bits >> 9 & 7]};
                memcpy(o + (uint64_t)y * pw, row, 4);
            }
        }
}

// ---- Sharper text / Sharper menus: the enlarging, off the frame
// A sheet was enlarged (text_upscale) in the frame that first used it, on this thread: 3-18 ms each, and a menu brings
// dozens at once - the map's first frame enlarged 49 sheets for 159 ms of its 214 (an M4, both settings at 4x), the
// inventory's 32. Then sheets of 128x128 texels or more were enlarged by a thread, but still went up in their large size at
// once with their texels repeated, and the smaller ones were made in the frame: at 4x the first inventory wrote 106 MB for
// the GPU in one frame of 106 ms, the first map 80 MB in 95 ms (a 5600X and an RTX 3060, 1440p, #1967).
// Now the frame sends the game's own texels only and the GPU stretches them into the image (enl_soft: as without the
// setting). The thread makes the sharp sheet with its smaller levels, straight into memory the GPU reads, and the sheet's
// next use copies that (vk_tex: enl_key), up to ENL_FRAME_BYTES a frame. Jobs are told apart by the texels and how they are
// enlarged, not by the texture: the same sheet in two textures is enlarged once, and a texture destroyed meanwhile
// leaves nothing to clean up. Results are kept ENL_KEEP_NS for a texture made again (a menu closed and opened).
// The button glyph sheet (glyphs.c) is drawn by the thread too, 11-15 ms at 4x: the frame draws it at the game's size
// (enl_glyphs). When only its icons change (another device, a menu opened with the keyboard), the ones up stay until then.
// SAVAGEWIND_SHARPER_SYNC=1: all of it in the frame.
#define ENL_KEEP_NS 20000000000ull
#define ENL_FRAME_BYTES (24u << 20)
typedef struct EnlJob {
    struct EnlJob *next;
    uint64_t key, used_ns, seq;   // (seq: the last submission that copies from buf)
    uint64_t frame;               // (when it was asked for)
    uint32_t pw, ph, s, layer, levels, wait;  // (wait: text_redraw_generation() to move on from before it is made again; 0: none)
    bool edges, taken, done;
    const TextSheetInfo *ti;
    uint8_t *plain;               // what it is made from: a sheet's texels
    GlyphSheetJob *glyphs;        // ... or the button glyphs
    VkBuffer buf;
    VmaAllocation mem;
} EnlJob;
typedef enum { ENL_FIRST, ENL_READY, ENL_REDRAW } EnlWhy;  // why a sheet goes up: new texels / its job is done / new outlines
static pthread_mutex_t enl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t enl_cond = PTHREAD_COND_INITIALIZER;
static EnlJob *enl_jobs;             // (enl_lock) every job, in the order they are made
static _Atomic uint32_t enl_gen = 1; // moves on with every job done
static EnlWhy enl_why;               // (render thread)
static uint64_t enl_frame, enl_frame_bytes;  // (render thread) copied in that frame

static uint64_t enl_bytes(uint32_t pw, uint32_t ph, uint32_t s, uint32_t levels) {
    uint64_t n = 0;
    for (uint32_t lv = 0; lv < levels; lv++) n += (uint64_t)(pw * s >> lv) * (ph * s >> lv);
    return n;
}

// An image and its smaller levels, one after the other in out (memory for the GPU: written only, in order). big is used up
static void enl_levels(uint8_t *big, uint32_t dw, uint32_t dh, uint32_t levels, uint8_t *out) {
    for (uint32_t lv = 0; lv < levels; lv++) {
        uint32_t w = dw >> lv, h = dh >> lv;
        memcpy(out, big, (uint64_t)w * h);
        out += (uint64_t)w * h;
        if (lv + 1 < levels)  // (2 x 2 texels -> 1, in place: each row is read before it is overwritten)
            for (uint32_t y = 0; y < h / 2; y++)
                for (uint32_t x = 0; x < w / 2; x++) {
                    const uint8_t *a = big + (uint64_t)y * 2 * w + x * 2, *z = a + w;
                    big[(uint64_t)y * (w / 2) + x] = (uint8_t)((a[0] + a[1] + z[0] + z[1] + 2) / 4);
                }
    }
}

// A sheet enlarged, with its smaller levels, in out.
// Returns what text_wait becomes: the outlines its glyphs are drawn from are still being made (text_redraw.c); 0: no.
static uint32_t enl_make(const uint8_t *plain, uint32_t pw, uint32_t ph, uint32_t s, bool edges, const TextSheetInfo *ti,
                         uint32_t layer, uint32_t levels, uint8_t *out) {
    const uint32_t dw = pw * s, dh = ph * s;
    uint32_t wait = 0;
    uint8_t *big = malloc((uint64_t)dw * dh);
    if (!big || !text_upscale(plain, pw, ph, s, edges, ti ? ti->cell_w : 0, ti ? ti->cell_h : 0, big)) {
        memset(out, 0, enl_bytes(pw, ph, s, levels));
        free(big);
        return 0;
    }
    // (the glyphs drawn again from their outlines, before the lower levels are made from them. Until those are made,
    // the sheet goes up as enlarged, and again once they are: vk_tex.)
    if (ti) {
        uint32_t gen = text_redraw_generation();  // (before: outlines made meanwhile still move it on)
        if (text_redraw_sheet(ti, layer, plain, pw, ph, big, s, vk_cache_dir()) < 0) wait = gen;
    }
    enl_levels(big, dw, dh, levels, out);
    free(big);
    return wait;
}

static void enl_free(EnlJob *j) {
    if (j->buf) vmaDestroyBuffer(g_vk.vma, j->buf, j->mem);
    free(j->plain);
    free(j);
}

// (enl_lock) done jobs past their time are let go, once no submission copies from them any more. Whether any is left
static bool enl_expire(void) {
    uint64_t now = SDL_GetTicksNS(), gpu = vk_completed_seq();
    for (EnlJob **p = &enl_jobs; *p;) {
        EnlJob *j = *p;
        if (j->done && now - j->used_ns > ENL_KEEP_NS && j->seq <= gpu) {
            *p = j->next;
            enl_free(j);
        } else p = &j->next;
    }
    return enl_jobs != NULL;
}

static void *enl_thread(void *arg) {
    (void)arg;
    prof_thread_name("sharper-sheets");
    pthread_mutex_lock(&enl_lock);
    for (;;) {
        EnlJob *j = enl_jobs;
        while (j && (j->done || j->taken)) j = j->next;
        if (!j) {
            if (enl_expire()) {  // (looked at again later: their memory isn't kept until a menu needs another sheet)
                struct timespec at;
                clock_gettime(CLOCK_REALTIME, &at);
                at.tv_sec += 5;
                pthread_cond_timedwait(&enl_cond, &enl_lock, &at);
            } else pthread_cond_wait(&enl_cond, &enl_lock);
            continue;
        }
        j->taken = true;  // (not done yet, so nobody lets it go)
        pthread_mutex_unlock(&enl_lock);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = enl_bytes(j->pw, j->ph, j->s, j->levels),
                                 .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VkBuffer buf = VK_NULL_HANDLE;
        VmaAllocation mem = NULL;
        uint32_t wait = 0;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info) == VK_SUCCESS) {
            uint8_t *big = j->glyphs ? malloc((uint64_t)j->pw * j->s * j->ph * j->s) : NULL;
            if (big) {
                glyphs_sheet_draw(j->glyphs, j->s, big);
                enl_levels(big, j->pw * j->s, j->ph * j->s, j->levels, info.pMappedData);
                free(big);
            } else if (j->plain) wait = enl_make(j->plain, j->pw, j->ph, j->s, j->edges, j->ti, j->layer, j->levels, info.pMappedData);
            else memset(info.pMappedData, 0, bi.size);
            vmaFlushAllocation(g_vk.vma, mem, 0, VK_WHOLE_SIZE);
        } else {
            buf = VK_NULL_HANDLE;
            LOG("[vk] sharper text: no memory for a sheet of %ux%u: it stays as the game has it\n", j->pw, j->ph);
        }
        free(j->plain), j->plain = NULL;
        free(j->glyphs), j->glyphs = NULL;
        pthread_mutex_lock(&enl_lock);
        j->buf = buf, j->mem = mem, j->wait = wait;
        j->used_ns = SDL_GetTicksNS();
        j->done = true;
        atomic_fetch_add(&enl_gen, 1);
    }
    return NULL;
}

static bool enl_async(void) {
    static int on = -1;
    if (on < 0) on = !getenv("SAVAGEWIND_SHARPER_SYNC");
    return on;
}

static EnlJob *enl_find(uint64_t key) {  // (enl_lock)
    EnlJob *j = enl_jobs;
    while (j && j->key != key) j = j->next;
    return j;
}

// Whether there is room in this frame for n more bytes of enlarged sheets (at least one always goes)
static bool enl_room(uint64_t n) {
    uint64_t frame = renderer_present_count();
    if (enl_frame != frame) enl_frame = frame, enl_frame_bytes = 0;
    return !enl_frame_bytes || enl_frame_bytes + n <= ENL_FRAME_BYTES;
}

// Whether the sheet a texture waits for (enl_key) has been enlarged: vk_tex asks when enl_gen has moved. later: it has, but
// this frame has copied enough: to ask again in the next one.
static bool enl_ready(uint64_t key, bool *later) {
    pthread_mutex_lock(&enl_lock);
    EnlJob *j = enl_find(key);
    bool ready = !j || j->done;  // (no job any more: up again, which makes one)
    *later = ready && j && !enl_room(enl_bytes(j->pw, j->ph, j->s, j->levels));
    pthread_mutex_unlock(&enl_lock);
    return ready && !*later;
}

static void enl_copy(VkCommandBuffer cb, TexBackend *b, VkBuffer buf, uint64_t off, uint32_t dw, uint32_t dh, uint32_t first,
                     uint32_t levels, uint32_t layer) {
    for (uint32_t lv = first; lv < levels; lv++) {
        uint32_t w = dw >> lv, h = dh >> lv;
        VkBufferImageCopy rg = {.bufferOffset = off, .bufferRowLength = w, .bufferImageHeight = h,
                                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
                                .imageExtent = {w < level_w(b, lv) ? w : level_w(b, lv), h < level_h(b, lv) ? h : level_h(b, lv), 1}};
        rec_CmdCopyBufferToImage(cb, buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        off += (uint64_t)w * h;
    }
}

// The game's own texels into the level of their size (the last), and from there stretched by the GPU into the larger ones
static void enl_soft(VkCommandBuffer cb, TexBackend *b, const uint8_t *plain, uint32_t pw, uint32_t ph, uint32_t layer) {
    VkSpan s = vk_transient_copy(plain, (uint64_t)pw * ph, 16);
    uint32_t last = b->levels - 1;
    enl_copy(cb, b, s.buf, s.off, pw << last, ph << last, last, b->levels, layer);
    for (uint32_t lv = last; lv > 0; lv--) {
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                               .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        rec_CmdPipelineBarrier2(cb, &di);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
                          .srcOffsets = {{0, 0, 0}, {(int32_t)level_w(b, lv), (int32_t)level_h(b, lv), 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv - 1, layer, 1},
                          .dstOffsets = {{0, 0, 0}, {(int32_t)level_w(b, lv - 1), (int32_t)level_h(b, lv - 1), 1}}};
        rec_CmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    }
}

// (enl_lock) A done job's sheet into the texture's image
static void enl_put(VkCommandBuffer cb, TexBackend *b, EnlJob *j, uint32_t layer) {
    j->used_ns = SDL_GetTicksNS();
    if (!j->buf) return;
    enl_room(0);  // (this frame's count)
    enl_frame_bytes += enl_bytes(j->pw, j->ph, j->s, j->levels);
    j->seq = vk_pending_seq();
    enl_copy(cb, b, j->buf, 0, j->pw * j->s, j->ph * j->s, 0, j->levels, layer);
    if (j->wait) b->text_wait = j->wait;
    if (j->frame) {
        LOG("[vk] sharper text: %ux%u sheet sharp %llu frames after its first\n", j->pw, j->ph,
            (unsigned long long)(renderer_present_count() - j->frame));
        j->frame = 0;
    }
}

// A texture of one layer whose job is done: its texels aren't decoded again. false: no such job any more
static bool enl_again(VkCommandBuffer cb, TexBackend *b) {
    if (enl_why != ENL_READY || b->layers > 1) return false;
    pthread_mutex_lock(&enl_lock);
    EnlJob *j = enl_find(b->enl_key);
    bool ok = j && j->done;
    if (ok) b->enl_key = 0, enl_put(cb, b, j, 0);
    pthread_mutex_unlock(&enl_lock);
    return ok;
}

static bool enl_start(void) {  // the thread, if it isn't there yet
    static bool started;
    if (!started) {
        pthread_t th;
        started = pthread_create(&th, NULL, enl_thread, NULL) == 0;
        if (started) pthread_detach(th);
    }
    return started;
}

// The button glyph sheet the same way (blocks: its BC4 blocks). false: something else is in its memory, or no job can be made.
static bool enl_glyphs(VkCommandBuffer cb, NvnTexture *t, TexBackend *b, const uint8_t *blocks, uint32_t wb, uint32_t hb) {
    const uint32_t pw = wb * 4, ph = hb * 4, s = b->glyph_scale, levels = b->levels;
    uint64_t key;
    GlyphSheetJob *g = glyphs_sheet_job(t->addr, t->pool->storage, t->pool->storage + t->pool->size, t->format, t->width,
                                        t->height, blocks, wb, hb, &key);
    if (!g) return false;
    key ^= (uint64_t)s << 8;
    pthread_mutex_lock(&enl_lock);
    EnlJob *j = enl_find(key);
    if (j && j->done && j->buf && (enl_why != ENL_FIRST || enl_room(enl_bytes(pw, ph, s, levels)))) {
        b->enl_key = 0;
        enl_put(cb, b, j, 0);
        pthread_mutex_unlock(&enl_lock);
        free(g);
        return true;
    }
    if (j) j->used_ns = SDL_GetTicksNS();  // (not let go meanwhile)
    bool failed = j && j->done && !j->buf;
    pthread_mutex_unlock(&enl_lock);
    if (failed || !enl_start()) { free(g); return false; }
    if (enl_why == ENL_FIRST) {
        uint8_t *plain = malloc((uint64_t)pw * ph);
        if (!plain) { free(g); return false; }
        glyphs_sheet_draw(g, 1, plain);
        enl_soft(cb, b, plain, pw, ph, 0);
        free(plain);
    }
    pthread_mutex_lock(&enl_lock);
    if (!j) {  // (jobs are only added on this thread; one that isn't done stays. First in line: it says which button to press)
        if (!(j = calloc(1, sizeof *j))) { pthread_mutex_unlock(&enl_lock); free(g); return false; }
        *j = (EnlJob){.next = enl_jobs, .key = key, .frame = renderer_present_count(), .pw = pw, .ph = ph, .s = s,
                      .levels = levels, .glyphs = g};
        enl_jobs = j;
        g = NULL;
        pthread_cond_signal(&enl_cond);
    }
    b->enl_key = key;
    b->enl_seen = j->done ? atomic_load(&enl_gen) - 1 : atomic_load(&enl_gen);
    pthread_mutex_unlock(&enl_lock);
    free(g);
    return true;
}

// A sheet up, by its job: sharp if that is done; else as the game has it (unless it is up already), with the job queued.
// false: no job can be made. *texel (malloc'd) is the job's from then on, and NULL here.
static bool enl_up(VkCommandBuffer cb, TexBackend *b, uint8_t **texel, uint32_t pw, uint32_t ph, bool edges, uint32_t layer) {
    uint8_t *plain = *texel;
    const TextSheetInfo *ti = b->text_info;
    const uint32_t s = b->text_scale, levels = b->levels;
    const uint64_t texels = (uint64_t)pw * ph;
    uint64_t key = hash_full(plain, texels);
    key ^= ((uint64_t)pw << 40 | (uint64_t)ph << 20 | s << 2 | (edges ? 1 : 0)) * 0x9E3779B97F4A7C15ull ^
           (ti ? ((uint64_t)ti->cell_w << 40 | (uint64_t)ti->cell_h << 16 | (layer + 1)) * 0xC2B2AE3D27D4EB4Full : 0);
    if (!key) key = 1;
    pthread_mutex_lock(&enl_lock);
    EnlJob *j = enl_find(key);
    bool soft = false;
    if (j && j->done && j->wait && enl_why == ENL_REDRAW && j->wait != text_redraw_generation()) {
        j->key = 0;  // (its glyphs' outlines have been made since: made again, this one expires)
        j = NULL;
    }
    if (j && j->done && (enl_why != ENL_FIRST || enl_room(enl_bytes(pw, ph, s, levels)))) {
        enl_put(cb, b, j, layer);
        if (!j->buf && enl_why == ENL_FIRST) enl_soft(cb, b, plain, pw, ph, layer);
        pthread_mutex_unlock(&enl_lock);
        return true;
    }
    if (!j) {
        j = enl_start() ? calloc(1, sizeof *j) : NULL;
        if (!j) {
            pthread_mutex_unlock(&enl_lock);
            return false;
        }
        if (enl_why == ENL_FIRST) enl_soft(cb, b, plain, pw, ph, layer);  // (first: the thread lets the texels go)
        soft = true;
        *texel = NULL;
        *j = (EnlJob){.key = key, .frame = renderer_present_count(), .pw = pw, .ph = ph, .s = s, .layer = layer, .levels = levels,
                      .edges = edges, .ti = ti, .plain = plain};
        EnlJob **p = &enl_jobs;
        while (*p) p = &(*p)->next;
        *p = j;
        pthread_cond_signal(&enl_cond);
    }
    b->enl_key = key;  // (up again when it is done: vk_tex)
    b->enl_seen = j->done ? atomic_load(&enl_gen) - 1 : atomic_load(&enl_gen);
    pthread_mutex_unlock(&enl_lock);
    if (enl_why == ENL_FIRST && !soft) enl_soft(cb, b, plain, pw, ph, layer);
    return true;
}

// Gameplay > Sharper text: a font sheet, decoded and enlarged (create_image made its image for that)
static void upload_text_sheet(VkCommandBuffer cb, NvnTexture *t, TexBackend *b, const LevelLayout *l, const uint8_t *src, bool linear,
                              uint32_t layer) {
    if (enl_again(cb, b)) return;
    uint32_t bc4 = t->format == 0x49, stride = bc4 ? 8 : 1, s = b->text_scale;
    uint32_t pw = l->wb * (bc4 ? 4 : 1), ph = l->hb * (bc4 ? 4 : 1), dw = pw * s, dh = ph * s;
    // (kept from sheet to sheet, on this thread: a menu brings dozens at once, and new memory costs more than filling it)
    static uint8_t *blocks;
    static uint64_t blocks_n;
    uint64_t need = (uint64_t)l->wb * l->hb * stride;
    if (need > blocks_n) free(blocks), blocks = malloc(need), blocks_n = blocks ? need : 0;
    uint8_t *plain = malloc((uint64_t)pw * ph);
    if (!blocks || !plain) { free(plain); return; }
    if (linear) for (uint32_t y = 0; y < l->hb; y++) memcpy(blocks + (uint64_t)y * l->wb * stride, src + (uint64_t)y * t->stride, l->wb * stride);
    else tegra_deswizzle(src, blocks, l->wb, l->hb, 1, stride, l->block_height_log2, l->block_depth_log2);
    if (bc4) bc4_channel(blocks, l->wb, l->hb, stride, 0, plain);
    else memcpy(plain, blocks, (uint64_t)pw * ph);
    // (the menus' textures are shapes and glows, not a letter's coverage: interpolated only, no edges redrawn)
    bool edges = bc4 && !b->menu_tex;
    if (!layer) b->enl_key = 0;  // (an array's layers: the last one still being enlarged is the one waited for)
    // A menu texture that is only fully off or fully on is a mask the layout cuts pieces with (#1317: the partial
    // hearts' quarter masks, 32x32): interpolated, its edge turned into a ramp, and two pieces cut by complementary
    // masks each covered part of the pixels along it, a light line between them. Such a mask is enlarged texel by texel.
    bool hard_mask = b->menu_tex && pw <= 64 && ph <= 64;  // (a mask is small: the hearts' are 32x32; a large one-bit picture keeps its smooth edges)
    for (uint64_t i = 0, n = (uint64_t)pw * ph; hard_mask && i < n; i++) hard_mask = plain[i] == 0 || plain[i] == 255;
    if (!hard_mask && enl_async() && b->levels == (s == 4 ? 3u : 2u) && enl_up(cb, b, &plain, pw, ph, edges, layer)) {
        free(plain);
        return;
    }
    VkSpan out = vk_transient(enl_bytes(pw, ph, s, b->levels), 16);
    if (hard_mask) {
        uint8_t *o = out.ptr;
        for (uint32_t lv = 0; lv < b->levels; lv++) {  // (its smaller levels, down to its own size: the same texels)
            uint32_t k = s >> lv ? s >> lv : 1, w = dw >> lv, h = dh >> lv;
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++) *o++ = plain[(uint64_t)(y / k) * pw + x / k];
        }
        static int nlog;
        if (nlog++ < 20) LOG("[vk] sharper menus: %ux%u mask (nvn %#x) enlarged texel by texel\n", pw, ph, t->format);
    } else {
        uint32_t wait = enl_make(plain, pw, ph, s, edges, b->text_info, layer, b->levels, out.ptr);
        if (wait) b->text_wait = wait;
    }
    free(plain);
    enl_copy(cb, b, out.buf, out.off, dw, dh, 0, b->levels, layer);
}

// The half heart (heart_half_enlarge): deswizzled, widened, one level
static void upload_heart_half(VkCommandBuffer cb, NvnTexture *t, TexBackend *b, const LevelLayout *l, const uint8_t *src,
                              uint32_t layer) {
    const uint32_t n = 48 * HEART_SCALE;
    uint8_t *lin = malloc((uint64_t)l->wb * l->hb * 2);
    if (!lin) return;
    tegra_deswizzle(src, lin, l->wb, l->hb, 1, 2, l->block_height_log2, l->block_depth_log2);
    VkSpan out = vk_transient((uint64_t)n * 48 * 2, 16);
    if (heart_half_known(l->w, l->h, lin, l->wb * 2)) heart_half_enlarge(lin, l->wb * 2, out.ptr);
    else memset(out.ptr, 0, (uint64_t)n * 48 * 2);  // (the game wrote something else there)
    free(lin);
    VkBufferImageCopy rg = {.bufferOffset = out.off, .bufferRowLength = n, .bufferImageHeight = 48,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1}, .imageExtent = {n, 48, 1}};
    rec_CmdCopyBufferToImage(cb, out.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
}

// Sharper text, the button glyph sheet (BC4) or one of the HUD's button textures (R8): drawn glyph_scale times larger
// (glyphs_draw_sheet, glyphs_draw_layout), and their mip levels down to the game's size (drawn smaller than the larger
// image, they would alias without them)
static void upload_glyph_sheet(VkCommandBuffer cb, NvnTexture *t, TexBackend *b, const LevelLayout *l, const uint8_t *src, bool linear) {
    if (enl_again(cb, b)) return;
    bool bc4 = t->format == 0x49;
    uint32_t k = b->glyph_scale, bpb = bc4 ? 8 : 1, dw = l->wb * (bc4 ? 4 : 1) * k, dh = l->hb * (bc4 ? 4 : 1) * k;
    uint8_t *blocks = malloc((uint64_t)l->wb * l->hb * bpb);
    if (!blocks) return;
    if (linear) for (uint32_t y = 0; y < l->hb; y++) memcpy(blocks + (uint64_t)y * l->wb * bpb, src + (uint64_t)y * t->stride, l->wb * bpb);
    else tegra_deswizzle(src, blocks, l->wb, l->hb, 1, bpb, l->block_height_log2, l->block_depth_log2);
    b->glyph_gen = glyphs_generation();
    b->enl_key = 0;
    if (bc4 && enl_async() && b->layers == 1 && b->levels == (k == 4 ? 3u : 2u) && enl_glyphs(cb, t, b, blocks, l->wb, l->hb)) {
        free(blocks);
        return;
    }
    uint8_t *big = calloc((uint64_t)dw * dh, 1);
    if (!big) { free(blocks); return; }
    if (bc4)
        glyphs_draw_sheet(t->addr, t->pool->storage, t->pool->storage + t->pool->size, t->format, t->width, t->height, blocks,
                          l->wb, l->hb, k, big);
    else glyphs_draw_layout(l->wb, l->hb, blocks, l->wb, k, big);
    free(blocks);
    VkSpan out = vk_transient(enl_bytes(dw, dh, 1, b->levels), 16);
    enl_levels(big, dw, dh, b->levels, out.ptr);
    free(big);
    enl_copy(cb, b, out.buf, out.off, dw, dh, 0, b->levels, 0);
}

// Its sampler (exec.c): filtering between those levels, which the game's own sampler for it doesn't. Biased half a
// level towards the larger ones: at 1440p a menu's icons are 1.35 times the game's sheet, and unbiased the 1x level
// made up half of what they showed (edges 1.8 pixels wide against 1.4); a whole level sharpened them a little more
// but brought back stair steps on round edges.
VkSampler vk_glyph_sampler(void) {
    static VkSampler s;
    if (!s) {
        VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                                  .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .mipLodBias = -0.5f,
                                  .maxLod = VK_LOD_CLAMP_NONE};
        VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s));
    }
    return s;
}

// Guest memory -> image for the levels in level_mask (bit per level), every layer or slice.
static void upload_levels(NvnTexture *t, TexBackend *b, uint32_t level_mask) {
    b->no_r8dcc = true;  // (opt r8_dcc: guest memory in it)
    const FormatInfo *fi = t->layout.fmt;
    VkFmt mf = fmt_of(t->format);
    if (!t->addr || t->target == 10 || !fi || !fi->bpb || !storage_readable(t, storage_size(t))) return;
    if (b->format != mf.vf && !b->astc_bw && !b->bc4_cpu) return;  // unsupported format: nothing sensible to copy
    vk_tex_wrote(b);
    VkCommandBuffer cb = vk_upload_cmd();
    uint32_t layers = t->layout.layers ? t->layout.layers : 1;
    if (layers > b->layers && b->depth == 1) layers = b->layers;
    bool linear = nvn_texture_flags_pitch(t->flags);
    uint64_t layer_size = linear ? t->stride * (t->layout.height ? t->layout.height : 1) : tegra_layer_size(&t->layout);
    uint32_t levels = t->layout.levels < b->levels ? t->layout.levels : b->levels;
    for (uint32_t layer = 0; layer < layers; layer++) {
        for (uint32_t lv = 0; lv < levels; lv++) {
            if (!((level_mask >> lv) & 1)) continue;
            LevelLayout l = tegra_level(&t->layout, lv);
            if (b->heart_half) {
                upload_heart_half(cb, t, b, &l, (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset, layer);
                continue;
            }
            if (b->glyph_scale) {
                upload_glyph_sheet(cb, t, b, &l, (const uint8_t *)(uintptr_t)t->addr + l.offset, linear);
                continue;
            }
            if (b->text_scale) {
                upload_text_sheet(cb, t, b, &l, (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset, linear, layer);
                continue;
            }
            if (b->bc4_cpu) {  // blocks -> linear block rows -> R8 texels (BC4: two endpoints, 3-bit indices)
                const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
                uint8_t *blocks = malloc((uint64_t)l.wb * l.hb * 8);
                if (linear) for (uint32_t y = 0; y < l.hb; y++) memcpy(blocks + (uint64_t)y * l.wb * 8, src + (uint64_t)y * t->stride, l.wb * 8);
                else tegra_deswizzle(src, blocks, l.wb, l.hb, 1, 8, l.block_height_log2, l.block_depth_log2);
                uint32_t pw = l.wb * 4, ph = l.hb * 4;
                VkSpan s = vk_transient((uint64_t)pw * ph, 16);
                bool sn = t->format == 0x4A;
                for (uint32_t by = 0; by < l.hb; by++)
                    for (uint32_t bx = 0; bx < l.wb; bx++) {
                        const uint8_t *k = blocks + ((uint64_t)by * l.wb + bx) * 8;
                        int e0 = sn ? (int8_t)k[0] : k[0], e1 = sn ? (int8_t)k[1] : k[1];
                        if (sn && e0 == -128) e0 = -127;
                        if (sn && e1 == -128) e1 = -127;
                        int pal[8] = {e0, e1};
                        // (signed: rounded to nearest, C division truncates towards zero)
                        if (e0 > e1) for (int i = 1; i < 7; i++) pal[i + 1] = sn ? (int)lround(((7 - i) * e0 + i * e1) / 7.0) : ((7 - i) * e0 + i * e1 + 3) / 7;
                        else {
                            for (int i = 1; i < 5; i++) pal[i + 1] = sn ? (int)lround(((5 - i) * e0 + i * e1) / 5.0) : ((5 - i) * e0 + i * e1 + 2) / 5;
                            pal[6] = sn ? -127 : 0;
                            pal[7] = sn ? 127 : 255;
                        }
                        uint64_t bits = 0;
                        for (int i = 0; i < 6; i++) bits |= (uint64_t)k[2 + i] << (8 * i);
                        for (int i = 0; i < 16; i++) {
                            int v = pal[(bits >> (3 * i)) & 7];
                            ((uint8_t *)s.ptr)[(uint64_t)(by * 4 + i / 4) * pw + bx * 4 + i % 4] = (uint8_t)v;
                        }
                    }
                free(blocks);
                static int nup;
                if (nup++ < 20) LOG("[vk] BC4 upload %ux%u level %u layer %u: first texels %02x %02x %02x %02x\n", l.w, l.h, lv, layer,
                                    ((uint8_t *)s.ptr)[0], ((uint8_t *)s.ptr)[1], ((uint8_t *)s.ptr)[2], ((uint8_t *)s.ptr)[3]);
                VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = pw, .bufferImageHeight = ph,
                                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
                                        .imageExtent = {l.w < level_w(b, lv) ? l.w : level_w(b, lv), l.h < level_h(b, lv) ? l.h : level_h(b, lv), 1}};
                rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
                continue;
            }
            if (b->astc_bw) {  // blocks -> linear block rows -> RGBA8 texels
                const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
                uint8_t *blocks = malloc((uint64_t)l.wb * l.hb * 16);
                if (linear) for (uint32_t y = 0; y < l.hb; y++) memcpy(blocks + (uint64_t)y * l.wb * 16, src + (uint64_t)y * t->stride, l.wb * 16);
                else tegra_deswizzle(src, blocks, l.wb, l.hb, 1, 16, l.block_height_log2, l.block_depth_log2);
                VkSpan s = vk_transient((uint64_t)l.w * l.h * 4, 16);
                uint64_t at0 = SDL_GetTicksNS();
                astc_decode_ldr(blocks, l.w, l.h, b->astc_bw, b->astc_bh, b->astc_srgb, s.ptr);
                perfcount_add(PC_ASTC_NS, SDL_GetTicksNS() - at0);
                perfcount_add(PC_ASTC_BYTES, (uint64_t)l.w * l.h * 4);
                free(blocks);
                VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = l.w, .bufferImageHeight = l.h,
                                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
                                        .imageExtent = {l.w < level_w(b, lv) ? l.w : level_w(b, lv), l.h < level_h(b, lv) ? l.h : level_h(b, lv), 1}};
                vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
                continue;
            }
            uint32_t row = l.wb * fi->bpb;
            uint64_t sz = (uint64_t)row * l.hb * l.d;
            bool expand = mf.expand_rgb && fi->bpb == 3;
            uint32_t out_row = expand ? l.wb * 4 : row;
            VkSpan s = vk_transient((uint64_t)out_row * l.hb * l.d, 16);
            uint8_t *lin = expand ? malloc(sz) : s.ptr;
            // The checks below read every texel, and s.ptr is memory for the GPU, very slow to read: the first menu opened
            // spent 284 ms in hw_illust_which and 55 ms in glyphs_apply on it. Those textures go through normal memory.
            uint8_t *mapped = NULL;
            if (lv == 0 && layer == 0 && !expand &&
                (t->format == 0x01 || t->format == 0x0D || ((t->format == 0x49 || t->format == 0x48 || t->format == 0x44) && glyphs_sheet_dims(t->width, t->height)))) {
                uint8_t *m = malloc(sz);
                if (m) mapped = lin, lin = m;
            }
            const uint8_t *src = (const uint8_t *)(uintptr_t)t->addr + layer * layer_size + l.offset;
            if (linear) {
                for (uint32_t y = 0; y < l.hb; y++) memcpy(lin + (uint64_t)y * row, src + (uint64_t)y * (t->stride ? t->stride : row), row);
            } else {
                // (staging memory nothing below looks at or changes: glyphs_apply only takes the sheets that went through
                // `mapped`, the two debugging aids read or paint every level)
                static int plain = -1;
                if (plain < 0) plain = getenv("SAVAGEWIND_DUMP_TEX3D") || getenv("SAVAGEWIND_DEBUG_MIP_COLOURS");
                uint64_t t0 = SDL_GetTicksNS();
                if (plain || lin != s.ptr || (t->pool && lv == 0 && layer == 0 && glyphs_sheet_dims(t->width, t->height)) ||
                    !tex_async_deswizzle(src, lin, l.wb, l.hb, l.d, fi->bpb, l.block_height_log2, l.block_depth_log2))
                    tegra_deswizzle(src, lin, l.wb, l.hb, l.d, fi->bpb, l.block_height_log2, l.block_depth_log2);
                perfcount_add(PC_TEX_ROWS_NS, SDL_GetTicksNS() - t0);
            }
            // (their number from before the drawing, which can take 50 ms: Button icons changed again meanwhile showed the
            // first choice until something else changed them, #1969)
            const uint32_t glyph_gen = lv == 0 && layer == 0 && lin != s.ptr ? glyphs_generation() : 0;
            if (lv == 0 && layer == 0 && (t->format == 0x49 || t->format == 0x48 || t->format == 0x44) && t->pool &&  // (button glyphs: device icons; BC3: a pack)
                glyphs_apply(t->addr, t->pool->storage, t->pool->storage + t->pool->size, t->format, t->width,
                             t->height, lin, l.wb, l.hb))
                b->glyph_gen = glyph_gen;
            if (lv == 0 && layer == 0 && t->format == 0x01 && !linear &&  // (the HUD's button textures, likewise)
                glyphs_apply_layout(t->format, l.w, l.h, lin, row))
                b->glyph_gen = glyph_gen;
            if (lv == 0 && layer == 0 && t->format == 0x0D && !linear) {  // (the Controls page's and tips' drawings)
                if (heart_half_known(l.w, l.h, lin, row)) heart_half_pad(lin, row);  // (and the hearts' halves)
                int which = hw_illust_which(l.w, l.h, lin, row), dev = glyphs_console();
                if (which >= 0) {
                    if (dev >= 0) hw_illust_draw(dev, which, l.w, l.h, lin, row);
                    LOG("[glyphs] Controls page drawing %d: device %d\n", which, dev);
                }
            }
            if (mapped) {
                memcpy(mapped, lin, sz);
                free(lin);
                lin = mapped;
            }
            if (t->target == 2 && lv == 0 && getenv("SAVAGEWIND_DUMP_TEX3D")) {  // (debugging) 3D texels as uploaded
                char path[128];
                snprintf(path, sizeof path, "build/tex3d_%llu_%ux%ux%u_f%x.raw", (unsigned long long)t->debug_id, l.w, l.h, l.d,
                         t->format);
                FILE *f = fopen(path, "wb");
                if (f) {
                    fwrite(lin, 1, sz, f);
                    fclose(f);
                    LOG("[vk] 3D texture #%llu at %llx flags %#x stride %llu levels %u bh %u bd %u saved as %s\n",
                        (unsigned long long)t->debug_id, (unsigned long long)t->addr, t->flags, (unsigned long long)t->stride, t->levels,
                        l.block_height_log2, l.block_depth_log2, path);
                }
            }
            if (t->layout.levels > 1) debug_mip_colour(lin, t->format, fi->bpb, (uint64_t)l.wb * l.hb * l.d, lv);
            if (expand) {  // RGB8 -> RGBA8
                uint8_t *o = s.ptr;
                uint64_t n = (uint64_t)l.wb * l.hb * l.d;
                for (uint64_t i = 0; i < n; i++) { o[i * 4] = lin[i * 3]; o[i * 4 + 1] = lin[i * 3 + 1]; o[i * 4 + 2] = lin[i * 3 + 2]; o[i * 4 + 3] = 255; }
                free(lin);
            }
            uint32_t w = l.w, hh = l.h, d = l.d;
            // the copy stays inside the image's level: a texture allocated at the internal resolution (16:9, render
            // target sized) can still be filled from the CPU - the save slots' screenshots on the title screen. Its
            // full-size data overran the scaled image (only the width was clamped): GPU writes past the allocation,
            // a device loss below 1x after a seed switch.
            if (w > level_w(b, lv)) w = level_w(b, lv);
            if (hh > level_h(b, lv)) hh = level_h(b, lv);
            VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = l.wb * fi->bw, .bufferImageHeight = l.hb * fi->bh,
                                    .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect, lv,
                                                         b->depth > 1 ? 0 : layer, 1},
                                    .imageExtent = {w, b->base_type == VK_IMAGE_VIEW_TYPE_1D || b->base_type == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? 1 : hh,
                                                    b->depth > 1 ? d : 1}};
            if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) && !b->add_stencil) continue;  // packed D/S: no CPU layout
            if (b->scalable && b->aspect == VK_IMAGE_ASPECT_COLOR_BIT && b->depth == 1 &&
                (l.w != level_w(b, lv) || l.h != level_h(b, lv))) {
                upload_scaled(cb, b, s, rg, l.w, l.h);
                continue;
            }
            vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        }
    }
}

// (debugging) SAVAGEWIND_TRACE_TEX=<w>x<h>[,<w>x<h>...] or all: textures keep a history of their last writes (draws
// into them with the textures those sample, copies, guest-memory uploads). When one is copied to a buffer (the CPU
// reads it: a screenshot), its history is logged, then those of the textures it was made from, 4 levels deep.
static int trace_mode = -1;  // 0 off, 1 the listed sizes, 2 every texture
static int trace_w[8], trace_h[8], trace_nsizes;
bool vk_trace_tex(NvnTexture *t) {
    if (trace_mode < 0) {
        const char *e = getenv("SAVAGEWIND_TRACE_TEX");
        trace_mode = !e ? 0 : !strcmp(e, "all") ? 2 : 1;
        for (const char *p = e; trace_mode == 1 && p && *p && trace_nsizes < 8;) {
            if (sscanf(p, "%dx%d", &trace_w[trace_nsizes], &trace_h[trace_nsizes]) == 2) trace_nsizes++;
            p = strchr(p, ',');
            if (p) p++;
        }
    }
    if (!trace_mode || !t) return false;
    if (trace_mode == 2) return true;
    for (int i = 0; i < trace_nsizes; i++)
        if ((int)t->width == trace_w[i] && (int)t->height == trace_h[i]) return true;
    return false;
}
#define TRACE_EVENTS 8
#define TRACE_SRCS 6
typedef struct {
    uint64_t mem;  // the texels' guest address (objects over the same memory share it), else the object
    unsigned n;
    uint64_t last_frame, last_key;  // an event repeated in a frame with the same key (a draw's shader) is kept once
    NvnTexture *src[TRACE_SRCS];    // the textures it was last made from (sampled by draws into it, copied)
    unsigned nsrc;
    char ev[TRACE_EVENTS][320];
} TraceHist;
static TraceHist *trace_tab;
#define TRACE_CAP (1u << 14)
static pthread_mutex_t trace_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t trace_mem(NvnTexture *t) { return t->addr ? t->addr : (uint64_t)(uintptr_t)t; }
static TraceHist *trace_entry(NvnTexture *t) {  // (lock held)
    if (!trace_tab && !(trace_tab = calloc(TRACE_CAP, sizeof *trace_tab))) return NULL;
    uint64_t m = trace_mem(t);
    uint32_t i = (uint32_t)((m >> 4) * 0x9E3779B97F4A7C15ull >> 40) & (TRACE_CAP - 1);
    for (uint32_t k = 0; k < 64; k++, i = (i + 1) & (TRACE_CAP - 1)) {
        if (trace_tab[i].mem == m) return &trace_tab[i];
        if (!trace_tab[i].mem) { trace_tab[i].mem = m; return &trace_tab[i]; }
    }
    return NULL;
}
void vk_trace_event(NvnTexture *t, uint64_t key, NvnTexture *const *srcs, int nsrcs, const char *fmt, ...) {
    if (!vk_trace_tex(t)) return;
    pthread_mutex_lock(&trace_lock);
    TraceHist *h = trace_entry(t);
    uint64_t frame = vk_frame_counter();
    if (h && !(key && h->n && h->last_frame == frame && h->last_key == key)) {
        h->last_frame = frame;
        h->last_key = key;
        char *e = h->ev[h->n++ % TRACE_EVENTS];
        int o = snprintf(e, sizeof h->ev[0], "frame %llu: #%llu f%#x ", (unsigned long long)frame,
                         (unsigned long long)t->debug_id, t->format);
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(e + o, sizeof h->ev[0] - (size_t)o, fmt, ap);
        va_end(ap);        for (int i = 0; i < nsrcs; i++) {
            bool have = !srcs[i] || trace_mem(srcs[i]) == trace_mem(t);
            for (unsigned k = 0; k < TRACE_SRCS && !have; k++) have = h->src[k] == srcs[i];
            if (!have) h->src[h->nsrc++ % TRACE_SRCS] = srcs[i];
        }
    }
    pthread_mutex_unlock(&trace_lock);
}
static void trace_dump(NvnTexture *t, int depth, NvnTexture **done, int *ndone) {  // (lock held)
    for (int i = 0; i < *ndone; i++) if (trace_mem(done[i]) == trace_mem(t)) return;
    if (*ndone < 64) done[(*ndone)++] = t;
    TraceHist *h = trace_entry(t);
    unsigned n = h ? h->n : 0, first = n > TRACE_EVENTS ? n - TRACE_EVENTS : 0;
    LOG("[trace] %*s#%llu %ux%u f%#x flags %#x target %u levels %u at %llx: last %u of %u events\n", depth * 2, "",
        (unsigned long long)t->debug_id, t->width, t->height, t->format, t->flags, t->target, t->levels,
        (unsigned long long)t->addr, n - first, n);
    for (unsigned j = first; j < n; j++) LOG("[trace] %*s  %s\n", depth * 2, "", h->ev[j % TRACE_EVENTS]);
    if (depth < 4 && h)
        for (unsigned k = 0; k < TRACE_SRCS && k < h->nsrc; k++) trace_dump(h->src[k], depth + 1, done, ndone);
}
void vk_trace_dump(NvnTexture *t) {
    if (!vk_trace_tex(t)) return;
    NvnTexture *done[64];
    int ndone = 0;
    pthread_mutex_lock(&trace_lock);
    trace_dump(t, 0, done, &ndone);
    pthread_mutex_unlock(&trace_lock);
    // and what they hold now: build/trace_<n>_<id>.png (the copied texture first, then its sources in dump order)
    extern void renderer_save_texture_tex(TexBackend *b, const char *path);
    static int saves;
    for (int i = 0; i < ndone && i < 6 && saves < 4; i++) {
        if (!done[i]->backend) continue;
        char path[96];
        snprintf(path, sizeof path, "build/trace_%d_%llu.png", saves * 10 + i, (unsigned long long)done[i]->debug_id);
        renderer_save_texture_tex(done[i]->backend, path);
    }
    saves++;
}

// A new image the GPU draws into before anything was uploaded to it starts as its guest memory, as the texture does on
// the console, where it is that memory. Vulkan hands out whatever an earlier image left in that video memory instead.
// BOTW keeps the dents in the sand around Link (the Molduga's wake, for one: 512x512 R16 signed) in a texture whose
// memory it zeroes on the CPU when it makes it, then only draws the dents into it and adds it to the terrain heights it
// writes into its height map. The image was first bound as a render target, so it kept another image's texels: after a
// fast travel, walls and slabs of sand, which the heights the CPU reads back for collision had too (#923). Not images
// cleared when made (float, scaled and depth targets), 3D or multisampled ones. SAVAGEWIND_VK_RT_FROM_MEMORY=0: as before.
static void first_draw_from_memory(NvnTexture *t, TexBackend *b) {
    static int on = -1;
    if (on < 0) on = !getenv("SAVAGEWIND_VK_RT_FROM_MEMORY") || atoi(getenv("SAVAGEWIND_VK_RT_FROM_MEMORY")) != 0;
    if (!on || b->gpu_owned || b->uploaded || b->cleared_new || b->scalable || b->samples > 1 || b->depth > 1 ||
        b->aspect != VK_IMAGE_ASPECT_COLOR_BIT || b->pending_rgba)
        return;
    upload_texture(t, b, false);
}

TexBackend *vk_tex(NvnTexture *t, bool for_render) {
    TexBackend *b = tex_backend(t);
    if (!for_render && !b->gpu_owned && vk_trace_tex(t))  // (CPU-owned: guest memory is uploaded when it changed)
        vk_trace_event(t, 1, NULL, 0, "use: CPU-owned, uploaded %d dynamic %d", b->uploaded, b->dynamic);
    if (b->pending_rgba) upload_pending(b);
    if (b->glyph_gen && b->glyph_gen != glyphs_generation()) {  // (button icons: other device)
        enl_why = ENL_REDRAW;
        upload_levels(t, b, 1);
        enl_why = ENL_FIRST;
    }
    if (b->text_wait && b->text_wait != text_redraw_generation()) {  // (a font sheet: outlines made since, text_redraw.c)
        b->text_wait = 0;
        enl_why = ENL_REDRAW;
        upload_levels(t, b, ~0u);
        enl_why = ENL_FIRST;
    }
    if (b->enl_key && b->enl_seen != atomic_load(&enl_gen)) {  // (a sheet up as it was: enlarged since? enl_up)
        uint32_t gen = atomic_load(&enl_gen);
        bool later;
        b->enl_seen = gen;
        if (enl_ready(b->enl_key, &later)) {
            enl_why = ENL_READY;
            upload_levels(t, b, ~0u);
            enl_why = ENL_FIRST;
        } else if (later) b->enl_seen = gen - 1;
    }
    // Levels nvnTextureWriteTexels filled go up now, also into an image the GPU draws into: BOTW writes level 0 of its
    // 32x32x32 noise that way and then renders the smaller levels from it (the noise stayed black: GPU-owned images
    // never read guest memory again).
    uint32_t written = __atomic_exchange_n(&t->cpu_levels, 0, __ATOMIC_ACQ_REL);
    if (written) {
        if (b->gpu_owned) upload_levels(t, b, written);
        else upload_texture(t, b, true);
    }
    if (for_render) {
        first_draw_from_memory(t, b);
        b->gpu_owned = true;
        if (b->track) tex_track_drop(b);  // (opt tex_track: no longer checked, so no longer protected)
    } else if (!b->gpu_owned) {
        extern uint64_t prof_up_ns;
        uint64_t t0 = prof_up_ns != ~0ull ? SDL_GetTicksNS() : 0;
        SW_ACC("tex/upload check");
        upload_texture(t, b, false);
        if (prof_up_ns != ~0ull) prof_up_ns += SDL_GetTicksNS() - t0;
    }
    return b;
}

void renderer_mark_gpu_owned(NvnTexture *t) {
    TexBackend *b = tex_backend(t);
    first_draw_from_memory(t, b);
    b->gpu_owned = true;
    if (b->track) tex_track_drop(b);  // (opt tex_track: as vk_tex for_render)
}

// Guest memory -> image for every level, whoever owns the image (exec.c: linear render targets the CPU wrote).
void vk_texture_reload(NvnTexture *t) {
    TexBackend *b = tex_backend(t);
    upload_levels(t, b, ~0u);
}
uint64_t vk_hash_bytes(const void *p, uint64_t n) { return hash_full(p, n); }

bool renderer_texture_scalable(NvnTexture *t) { return tex_backend(t)->scalable; }

// Render at the output scale from now on: a target drawn into together with scaled ones (its contents so far, kept
// at the guest size, are dropped: the pass about to run writes it).
void renderer_make_scalable(NvnTexture *t) { vk_make_scalable_like(t, NULL); }

// ... at the scale of `like` (another attachment of the same pass; NULL: the scene's). Never the shadow maps' scale:
// BOTW copies each terrain tile it streams in into its layer of the terrain's arrays in a pass with a 512x512 depth
// target, which the shadow rule takes. The array was made again at that scale (8192x8192x8 at Extreme) with the tiles
// copied so far lost: after loading a save, the sand around was dark and without grass until a fast travel (#1574,
// #1470). A colour target in such a pass keeps its size; the pass draws at it (the depth target is the bigger one).
void vk_make_scalable_like(NvnTexture *t, NvnTexture *like) {
    TexBackend *b = tex_backend(t);
    uint8_t g = like ? tex_backend(like)->rs_group : RS_SCENE;
    if (b->native_post || b->rs_group || !g || g == RS_SHADOW || (t->target != 1 && t->target != 4) || t->samples > 1) return;  // (a group stays)
    b->rs_group = g;
    destroy_image(b);
    create_image(t, b);
}

bool vk_native_post_target(NvnTexture *t) {
    TexBackend *b = tex_backend(t);
    if (b->native_post) return false;
    b->native_post = true;
    if (!b->rs_group) return false;
    // The caller ended the previous render pass. Image destruction and view
    // destruction are deferred until submitted work finishes, as for a resize.
    b->rs_group = RS_NONE;
    destroy_image(b);
    create_image(t, b);
    return true;
}

// A target found in a feedback loop (exec.c) made again without its view format list, contents copied: RADV keeps no
// DCC in the feedback loop layout, and decompressed the whole image each time a pass moved it there (the G-buffer
// target BOTW's terrain reads and writes: the start of each of its passes 0.12 -> 1.39 ms of GPU on a Radeon 660M).
void vk_texture_drop_format_list(NvnTexture *t) {
    TexBackend *b = tex_backend(t);
    if (!b->nview_fmt || !b->image) return;
    VkImage old = b->image;
    VmaAllocation old_mem = b->mem;
    views_forget(b);
    texmem_forget(b);
    b->image = VK_NULL_HANDLE;
    b->mem = VK_NULL_HANDLE;
    create_image(t, b);  // (feedback_seen: no list; its layout is set in the upload buffer, which runs first)
    VkImageCopy r[16];
    uint32_t n = b->levels < 16 ? b->levels : 16;
    for (uint32_t lv = 0; lv < n; lv++) {
        uint32_t w = b->width >> lv, h = b->height >> lv, d = b->depth >> lv;
        r[lv] = (VkImageCopy){.srcSubresource = {b->aspect, lv, 0, b->layers}, .dstSubresource = {b->aspect, lv, 0, b->layers},
                              .extent = {w ? w : 1, h ? h : 1, d ? d : 1}};
    }
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    rec_CmdCopyImage(cb, old, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, n, r);
    vk_full_barrier(cb);
    vk_tex_wrote(b);
    defer((Dead){.img = old, .mem = old_mem});
}

uint8_t vk_texture_scale_group(NvnTexture *t) { return tex_backend(t)->rs_group; }
bool renderer_is_gpu_owned(NvnTexture *t) { return tex_backend(t)->gpu_owned; }

// Host-produced texel data (decoded video, any thread): applied on the render thread at the texture's next use.
void renderer_upload_rgba(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride) {
    TexBackend *b = t->backend;
    if (!b) return;  // the game binds the texture before decoding into it; first frames may arrive earlier
    size_t bytes = (size_t)stride * h;
    if (!bytes) return;
    void *copy = malloc(bytes);
    if (!copy) return;
    memcpy(copy, rgba, bytes);
    pthread_mutex_lock(&pending_lock);
    free(b->pending_rgba);
    b->pending_rgba = copy;
    b->pending_w = w; b->pending_h = h; b->pending_stride = stride;
    b->gpu_owned = true;
    pthread_mutex_unlock(&pending_lock);
}

// ================================================================== views
#define VIEW_TAB 16384
typedef struct { TexBackend *b; uint64_t k1, k2; VkImageView view; } ViewEnt;
static ViewEnt view_tab[VIEW_TAB];

// Views may still be referenced by submitted or pending work: destroyed once that has completed.
void vk_views_forget(TexBackend *b) { views_forget(b); }
uint32_t vk_view_gen;  // bumped whenever a cached view may be destroyed (exec.c's per-frame texture memo)
uint64_t vk_wgen;      // TexBackend.wgen's source (vk_tex_wrote)
// (crash report, record.c) the image a view is of, from the view table; no lock: the process is going down
void vk_view_describe(VkImageView v, char *s, size_t n) {
    if (!v) { snprintf(s, n, "(none)"); return; }
    for (int i = 0; i < VIEW_TAB; i++) {
        TexBackend *b = view_tab[i].b;
        if (view_tab[i].view != v || !b) continue;
        snprintf(s, n, "of a %ux%ux%u image, format %d, view type %d, %u levels, %u layers, %u samples%s", b->width, b->height,
                 b->depth, (int)b->format, (int)b->base_type, b->levels, b->layers, b->samples,
                 b->not_attachable ? ", not attachable" : "");
        return;
    }
    snprintf(s, n, "not in the view table (a backend's own image, or destroyed)");
}

static void views_forget(TexBackend *b) {
    vk_view_gen++;
    for (int i = 0; i < VIEW_TAB; i++)
        if (view_tab[i].b == b) { defer((Dead){.view = view_tab[i].view}); view_tab[i].b = NULL; view_tab[i].view = VK_NULL_HANDLE; }
}

static void evict_idle_images(void) {
    for (int i = g_nidle - 1; i >= 0; i--) {
        TexBackend *b = g_idle[i];
        if (b->gpu_owned || b->kept || b->pending_rgba) continue;
        // The caller drained the GPU; these unreferenced images can be rebuilt from guest memory.
        vk_view_gen++;
        for (int j = 0; j < VIEW_TAB; j++)
            if (view_tab[j].b == b) {
                vkDestroyImageView(g_vk.dev, view_tab[j].view, NULL);
                view_tab[j].b = NULL;
                view_tab[j].view = VK_NULL_HANDLE;
            }
        keyed_remove(b);
        idle_remove(b);
        images_remove(b);
        if (b->image) vk_hdr_image_gone(b->image);  // (a present record may still name it)
        if (b->image) vmaDestroyImage(g_vk.vma, b->image, b->mem);
        pending_drop(b);
        free(b);
    }
}

VkImageView vk_image_view(TexBackend *b, VkImageViewType type, VkFormat fmt, uint32_t lv0, uint32_t nlv, uint32_t ly0,
                          uint32_t nly, VkComponentMapping sw, VkImageAspectFlags aspect) {
    fmt = vk_view_format(b, fmt);  // (g_vk.lean_usage: only the listed formats)
    uint64_t k1 = (uint64_t)type | (uint64_t)fmt << 8 | (uint64_t)lv0 << 40 | (uint64_t)nlv << 48 | (uint64_t)aspect << 56;
    uint64_t k2 = (uint64_t)ly0 | (uint64_t)nly << 16 | (uint64_t)sw.r << 32 | (uint64_t)sw.g << 40 | (uint64_t)sw.b << 48 | (uint64_t)sw.a << 56;
    uint64_t h = ((uint64_t)(uintptr_t)b * 0x9E3779B97F4A7C15ull) ^ (k1 * 0xC2B2AE3D27D4EB4Full) ^ (k2 * 0x165667B19E3779F9ull);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VIEW_TAB - 1);
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VIEW_TAB - 1)) {
        ViewEnt *e = &view_tab[slot];
        if (e->b == b && e->k1 == k1 && e->k2 == k2) return e->view;
        if (!e->b) break;
    }
    extern uint64_t prof_views_created;
    prof_views_created++;
    SW_TALLY("tex/views created");
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = b->image, .viewType = type,
                                .format = fmt, .components = sw, .subresourceRange = {aspect, lv0, nlv, ly0, nly}};
    VkImageView v;
    if (vkCreateImageView(g_vk.dev, &vi, NULL, &v) != VK_SUCCESS) {
        static int nfail;
        if (nfail++ < 20) LOG("[vk] view failed: type %d fmt %d (image fmt %d) levels %u+%u layers %u+%u\n", type, fmt, b->format, lv0, nlv, ly0, nly);
        return VK_NULL_HANDLE;
    }
    ViewEnt *e = &view_tab[slot];
    if (e->b) { defer((Dead){.view = e->view}); vk_view_gen++; }  // evict (16 probes taken)
    *e = (ViewEnt){b, k1, k2, v};
    return v;
}

static VkImageViewType view_type_for(int textype) {
    switch (textype) {
    case TEXTYPE_1D: return VK_IMAGE_VIEW_TYPE_1D;
    case TEXTYPE_3D: return VK_IMAGE_VIEW_TYPE_3D;
    case TEXTYPE_CUBE: return VK_IMAGE_VIEW_TYPE_CUBE;
    case TEXTYPE_2D_ARRAY: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case TEXTYPE_CUBE_ARRAY: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case TEXTYPE_1D_ARRAY: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}

static const VkComponentMapping IDENTITY = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};

// The component mapping a sampled colour texture is read with: its view's NVN swizzle (or the texture's), and alpha 1
// for formats that have none.
VkComponentMapping vk_sample_swizzle(NvnTexture *t, const NvnTextureView *v) {
    VkComponentMapping sw = IDENTITY;
    const uint8_t *s = v && (v->setmask & 8) ? v->swizzle : t->swizzle;
    uint8_t c[4];
    for (int i = 0; i < 4; i++) c[i] = s[i] <= 5 ? s[i] : (uint8_t)(2 + i);
    if (c[0] || c[1] || c[2] || c[3]) {  // never set: identity
        if (fmt_of(t->format).alpha_one)
            for (int i = 0; i < 4; i++) if (c[i] == 5) c[i] = 1;
        // NVN swizzle 0 zero, 1 one, 2..5 r,g,b,a == VkComponentSwizzle - 1
        sw = (VkComponentMapping){(VkComponentSwizzle)(c[0] + 1), (VkComponentSwizzle)(c[1] + 1), (VkComponentSwizzle)(c[2] + 1),
                                  (VkComponentSwizzle)(c[3] + 1)};
    } else if (fmt_of(t->format).alpha_one) {
        sw.a = VK_COMPONENT_SWIZZLE_ONE;
    }
    return sw;
}

static bool is_bc(VkFormat f) { return f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK; }

// Attachment view for a draw into the blocks of level lv, layer or 3D slice z of BC image b, a texel a 4x4 block in format
// fmt (the game's view: RGBA16 UINT for 8-byte blocks): a view of b->block_lv[lv], made for it, that vk_block_flush
// copies (or, Mali's R8 images, decodes) into that level and slice of b after the pass.
static VkImageView block_view(TexBackend *b, VkFormat fmt, uint32_t lv, uint32_t z) {
    if (lv >= 16 || lv >= b->levels) return VK_NULL_HANDLE;
    TexBackend *s = b->block_lv[lv];
    if (s && s->format != fmt) {
        destroy_image(s);
        free(s);
        s = b->block_lv[lv] = NULL;
        if (b->block_level == lv) b->block = NULL;
    }
    if (!s) {
        if (!format_supports(fmt, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return VK_NULL_HANDLE;
        s = calloc(1, sizeof *s);
        s->format = fmt;
        s->width = (level_w(b, lv) + 3) / 4, s->height = (level_h(b, lv) + 3) / 4;
        s->depth = s->layers = s->levels = s->samples = 1;
        s->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        s->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        {   // (Mali R8 path) storage usage keeps ARM's driver from compressing the blocks (AFBC) or skipping tiles it
            // thinks unchanged (transaction elimination): the bit-exact integers are the whole point of this image.
            // SAVAGEWIND_VK_BLOCK_AFBC=1: allowed.
            static int afbc = -1;
            if (afbc < 0) afbc = getenv("SAVAGEWIND_VK_BLOCK_AFBC") != NULL;
            if (b->bc4_cpu && !afbc && format_supports(fmt, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                                .extent = {s->width, s->height, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &s->image, &s->mem, NULL) != VK_SUCCESS) {
            free(s);
            return VK_NULL_HANDLE;
        }
        vk_image_init_layout(vk_upload_cmd(), s->image, VK_IMAGE_ASPECT_COLOR_BIT);
        b->block_lv[lv] = s;
    }
    b->block = s;
    b->block_level = (uint8_t)lv;
    b->block_slice = (uint16_t)z;
    b->block_pending = true;
    return vk_image_view(s, VK_IMAGE_VIEW_TYPE_2D, fmt, 0, 1, 0, 1, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
}

// A texel of b->block is a block of b: an image copy between the two formats moves texels into blocks as they are
static bool bc4_decode(VkCommandBuffer cb, TexBackend *b);
void vk_block_flush(VkCommandBuffer cb, TexBackend *b) {
    TexBackend *s = b->block;
    if (!s) return;
    vk_tex_wrote(b);
    if (b->bc4_cpu) { bc4_decode(cb, b); return; }
    vk_full_barrier(cb);
    bool vol = b->base_type == VK_IMAGE_VIEW_TYPE_3D;  // (a 3D image's slice is a depth offset, an array's a layer)
    VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, b->block_level, vol ? 0 : b->block_slice, 1},
                     .dstOffset = {0, 0, vol ? b->block_slice : 0}, .extent = {s->width, s->height, 1}};
    rec_CmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_full_barrier(cb);
}

// BC4 blocks drawn by the GPU (b->block, a texel a block) -> b's R8 texels, on the GPU: the blocks copied into a scratch
// buffer, a compute shader writes their texels (one uint a block row) after them, copied into b. Mali never decodes BC4.
static struct { bool tried, ok; VkBuffer buf; VmaAllocation mem; VkDescriptorSetLayout sl; VkPipelineLayout pl;
                VkPipeline pipe; VkDescriptorPool pool; VkDescriptorSet set; } g_bc4d;
#define BC4D_SIZE (6u << 20)
static const char *BC4D_SRC =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(std430, binding = 0) buffer B { uint d[]; };\n"
    "layout(push_constant) uniform P { uint bw, bh, out_off, snorm; } p;\n"
    "int endp(uint v) { return p.snorm != 0u ? max(int(v << 24) >> 24, -127) : int(v); }\n"
    "void main() {\n"
    "  uvec2 k = gl_GlobalInvocationID.xy;\n"
    "  if (k.x >= p.bw || k.y >= p.bh) return;\n"
    "  uint i = 2u * (k.y * p.bw + k.x), lo = d[i], hi = d[i + 1u];\n"
    "  int e0 = endp(lo & 255u), e1 = endp((lo >> 8) & 255u);\n"
    "  int pal[8];\n"
    "  pal[0] = e0; pal[1] = e1;\n"
    "  if (e0 > e1) { for (int j = 1; j < 7; j++) pal[j + 1] = int(round(float((7 - j) * e0 + j * e1) / 7.0)); }\n"
    "  else { for (int j = 1; j < 5; j++) pal[j + 1] = int(round(float((5 - j) * e0 + j * e1) / 5.0));\n"
    "         pal[6] = p.snorm != 0u ? -127 : 0; pal[7] = p.snorm != 0u ? 127 : 255; }\n"
    "  for (uint r = 0u; r < 4u; r++) {\n"
    "    uint row = 0u;\n"
    "    for (uint c = 0u; c < 4u; c++) {\n"
    "      uint pos = 16u + 3u * (r * 4u + c), ix;\n"
    "      if (pos + 3u <= 32u) ix = (lo >> pos) & 7u;\n"
    "      else if (pos >= 32u) ix = (hi >> (pos - 32u)) & 7u;\n"
    "      else ix = ((lo >> pos) | (hi << (32u - pos))) & 7u;\n"
    "      row |= (uint(pal[ix]) & 255u) << (8u * c);\n"
    "    }\n"
    "    d[p.out_off + (k.y * 4u + r) * p.bw + k.x] = row;\n"
    "  }\n"
    "}\n";

static bool bc4d_init(void) {
    if (g_bc4d.tried) return g_bc4d.ok;
    g_bc4d.tried = true;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BC4D_SIZE,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &g_bc4d.buf, &g_bc4d.mem, NULL) != VK_SUCCESS) goto fail;
    VkDescriptorSetLayoutBinding lb = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &lb};
    if (vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &g_bc4d.sl) != VK_SUCCESS) goto fail;
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &g_bc4d.sl,
                                      .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(g_vk.dev, &pli, NULL, &g_bc4d.pl) != VK_SUCCESS) goto fail;
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps};
    if (vkCreateDescriptorPool(g_vk.dev, &dpi, NULL, &g_bc4d.pool) != VK_SUCCESS) goto fail;
    VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = g_bc4d.pool,
                                       .descriptorSetCount = 1, .pSetLayouts = &g_bc4d.sl};
    if (vkAllocateDescriptorSets(g_vk.dev, &dai, &g_bc4d.set) != VK_SUCCESS) goto fail;
    VkDescriptorBufferInfo dbi = {g_bc4d.buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_bc4d.set, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    size_t n = 0;
    uint32_t *spv = vk_glsl_to_spirv(BC4D_SRC, STAGE_COMPUTE, "bc4-decode", &n);
    if (!spv) goto fail;
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    if (!m) goto fail;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = g_bc4d.pl};
    VkResult r = vk_create_compute_pipelines(VK_NULL_HANDLE, 1, &ci, &g_bc4d.pipe);
    vkDestroyShaderModule(g_vk.dev, m, NULL);
    if (r != VK_SUCCESS) goto fail;
    g_bc4d.ok = true;
    LOG("[vk] BC4 drawn by the GPU: decoded on the GPU (compute)\n");
    return true;
fail:
    LOG("[vk] BC4 GPU decoder unavailable: BC4 textures the GPU draws into stay empty\n");
    return false;
}

static bool bc4_decode(VkCommandBuffer cb, TexBackend *b) {
    TexBackend *s = b->block;
    uint32_t bw = s->width, bh = s->height, lv = b->block_level;
    uint64_t in = (uint64_t)bw * bh * 8, out = (uint64_t)bw * bh * 16;
    if (!bc4d_init()) return false;
    if (in + out > BC4D_SIZE) {
        static int nbig;
        if (nbig++ < 4) LOG("[vk] BC4 drawn by the GPU: %ux%u blocks don't fit the decoder's buffer, not decoded\n", bw, bh);
        return false;
    }
    vk_full_barrier(cb);
    VkBufferImageCopy c1 = {.bufferOffset = 0, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {bw, bh, 1}};
    rec_CmdCopyImageToBuffer(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, g_bc4d.buf, 1, &c1);
    vk_full_barrier(cb);
    uint32_t pc[4] = {bw, bh, (uint32_t)(in / 4), b->format == VK_FORMAT_R8_SNORM};
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_bc4d.pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_bc4d.pl, 0, 1, &g_bc4d.set, 0, NULL);
    rec_CmdPushConstants(cb, g_bc4d.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    rec_CmdDispatch(cb, (bw + 7) / 8, (bh + 7) / 8, 1);
    vk_full_barrier(cb);
    VkBufferImageCopy c2 = {.bufferOffset = in, .bufferRowLength = bw * 4, .bufferImageHeight = bh * 4,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1},
                            .imageExtent = {level_w(b, lv), level_h(b, lv), 1}};
    rec_CmdCopyBufferToImage(cb, g_bc4d.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c2);
    vk_full_barrier(cb);
    vk_dyn_forget();  // (the compute pipeline bound in the main command buffer)
    static int nlog;
    if (nlog++ < 10) LOG("[vk] BC4 decode on the GPU: %ux%u level %u (%ux%u blocks)\n", level_w(b, lv), level_h(b, lv), lv, bw, bh);
    return true;
}

// render: attachment view (one level, one layer). Otherwise a sampled view of type want_textype (TEXTYPE_*),
// with the NVN component swizzle, converting between compatible types the way renderer.m does.
VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype) {
    TexBackend *b = vk_tex(t, render);
    if (!has_view) v = NULL;
    VkFormat fmt = b->format;
    if (render && b->bc4_cpu && v && (v->setmask & 4) && !is_bc(fmt_of(v->format).vf)) {
        // A BC4 texture the game encodes on the GPU (NPC speech bubbles: drawn into its blocks). The draw goes into a
        // block-sized image, and vk_block_flush decodes it into this R8 image on the GPU (bc4_decode): Mali's own BC4
        // never comes into it. SAVAGEWIND_VK_BC4_DRAWN=bc4: a real BC4 image instead (copied into, Mali samples it).
        static int as_bc4 = -1;
        if (as_bc4 < 0) as_bc4 = getenv("SAVAGEWIND_VK_BC4_DRAWN") && !strcmp(getenv("SAVAGEWIND_VK_BC4_DRAWN"), "bc4");
        uint32_t lv = (v->setmask & 1) ? v->base_level : 0;
        static int nlog;
        if (nlog++ < 20) LOG("[vk] BC4 texture %ux%u (%u levels, %u layers) at %llx drawn into: level %u through view fmt %#x, %s\n",
                             t->width, t->height, b->levels, b->layers, (unsigned long long)t->addr, lv, v->format,
                             as_bc4 ? "kept as BC4 on the GPU" : "decoded on the GPU to R8");
        if (as_bc4) {
            b->gpu_bc4 = true;
            destroy_image(b);
            create_image(t, b);
            b->gpu_owned = true;
        } else if (b->layers == 1 && b->depth == 1 && lv < b->levels) {
            // (every level: the R8 image's own levels never take the game's integers; a level the game encodes but
            // that wasn't decoded would show whenever the bubble is drawn smaller than its texture)
            return block_view(b, fmt_of(v->format).vf, lv, 0);
        } else {
            static int nskip;
            if (nskip++ < 4) LOG("[vk] BC4 texture drawn into at level %u layer %u of %u: not handled (stays as uploaded)\n", lv,
                                 (v->setmask & 2) ? v->min_layer : 0, b->layers);
            return VK_NULL_HANDLE;
        }
    }
    if (v && (v->setmask & 4) && !(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
        VkFormat vf = fmt_of(v->format).vf;
        if (vk_format(t->format) == b->format) fmt = vf;  // (fallback images keep their own format)
    }
    uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0;
    uint32_t nlv = v && (v->setmask & 1) && v->num_levels ? v->num_levels : b->levels - (lv0 < b->levels ? lv0 : 0);
    uint32_t ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
    uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : b->layers - (ly0 < b->layers ? ly0 : 0);
    if (lv0 >= b->levels) lv0 = b->levels - 1;
    if (b->text_scale || b->glyph_scale) nlv = b->levels;  // (the mip levels the game doesn't know of: create_image)
    if (lv0 + nlv > b->levels) nlv = b->levels - lv0;
    if (ly0 >= b->layers) ly0 = b->layers - 1;
    if (ly0 + nly > b->layers) nly = b->layers - ly0;
    static int block_all = -1;  // SAVAGEWIND_VK_BLOCK_ALL=0: single-layer 2D level 0 only, as before (A/B)
    if (block_all < 0) block_all = !getenv("SAVAGEWIND_VK_BLOCK_ALL") || atoi(getenv("SAVAGEWIND_VK_BLOCK_ALL")) != 0;
    if (render && fmt != b->format && is_bc(b->format) && !is_bc(fmt) &&
        (block_all || (lv0 == 0 && b->layers == 1 && b->depth == 1))) {
        // (drawn into through a view of its blocks: any level, and one layer of an array or one slice of a volume. A 3D
        // view's layer is the slice, as for the uncompressed volumes below; a slice past the level's depth is its last)
        uint32_t z = ly0;
        if (b->base_type == VK_IMAGE_VIEW_TYPE_3D) {
            uint32_t d = b->depth >> lv0 ? b->depth >> lv0 : 1;
            z = v && (v->setmask & 2) ? v->min_layer : 0;
            if (z >= d) z = d - 1;
        }
        return block_view(b, fmt, lv0, z);
    }
    if (render) {
        // A view to draw into must be of an image made to be drawn into, in a format that can be (the image's usage,
        // the view format's features). Anything else, such as a compressed image's blocks the path above doesn't take
        // (a level past the first, an array layer), is an invalid attachment: NVIDIA draws it or drops it, while Intel's
        // Windows driver crashed in vkCmdBeginRendering on such a view (Arc B580 in 0.3.1, #247, where BOTW's NPC
        // speech bubbles drew into a BC4 texture through such a view before the block image above existed). No view:
        // begin_pass (exec.c) leaves that target out of the pass, its draws land nowhere, as for a missing target.
        bool ds = b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        if (b->not_attachable || (!ds && fmt != b->format && !format_supports(fmt, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))) {
            static int nlog;
            if (nlog++ < 20)
                LOG("[vk] texture #%llu (nvn fmt %#x, %ux%ux%u target %u) can't be drawn into as format %d: left out of the pass\n",
                    (unsigned long long)t->debug_id, t->format, t->width, t->height, t->depth, t->target, (int)fmt);
            return VK_NULL_HANDLE;
        }
        if (!b->rt_noted && !ds) {  // (which colour targets the game marks compressible: SAVAGEWIND_VK_LEAN_USAGE=2)
            b->rt_noted = true;
            static int nlog;
            if ((uint64_t)b->width * b->height > 512 * 512 && nlog++ < 100)
                LOG("[vk] colour target #%llu %ux%u (image %ux%u, %u layers) drawn into: nvn fmt %#x flags %#x, format %d, "
                    "%u listed view formats\n", (unsigned long long)t->debug_id, t->width, t->height, b->width, b->height,
                    b->layers, t->format, t->flags, b->format, b->nview_fmt);
        }
        if (b->base_type == VK_IMAGE_VIEW_TYPE_3D) {
            // One slice of one level (the view's layer is the slice), as a 2D view of the 2D-array-compatible image.
            // BOTW renders the levels of its 3D noise and an 8x8x8 light volume slice by slice.
            uint32_t z = v && (v->setmask & 2) ? v->min_layer : 0, d = b->depth >> lv0 ? b->depth >> lv0 : 1;
            if (!b->slices_renderable || z >= d) return VK_NULL_HANDLE;
            return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, fmt, lv0, 1, z, 1, IDENTITY, b->aspect);
        }
        return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, fmt, lv0, 1, ly0, 1, IDENTITY, b->aspect);
    }
    VkImageAspectFlags aspect = b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect;
    VkComponentMapping sw = IDENTITY;
    if (!(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) &&
        (b->samples == 1 || want_textype == TEXTYPE_2D_MS)) sw = vk_sample_swizzle(t, v);
    VkImageViewType want = view_type_for(want_textype);
    VkImageViewType have = b->base_type;
    if (want_textype == TEXTYPE_2D_MS) {
        if (b->samples <= 1 || (have != VK_IMAGE_VIEW_TYPE_2D && have != VK_IMAGE_VIEW_TYPE_2D_ARRAY))
            return vk_dummy_view(want_textype);
        return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, fmt, 0, 1, ly0, 1, sw, aspect);
    }
    if (b->samples > 1) return vk_dummy_view(want_textype);  // ordinary sampler2D can't read a multisampled image
    if (want == have) {
        if (have == VK_IMAGE_VIEW_TYPE_CUBE) nly = 6;
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, nly, sw, aspect);
    }
    if (want == VK_IMAGE_VIEW_TYPE_2D && (have == VK_IMAGE_VIEW_TYPE_2D_ARRAY || have == VK_IMAGE_VIEW_TYPE_CUBE))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, 1, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_2D_ARRAY && (have == VK_IMAGE_VIEW_TYPE_2D || have == VK_IMAGE_VIEW_TYPE_CUBE))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, have == VK_IMAGE_VIEW_TYPE_CUBE ? nly : 1, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_CUBE && have == VK_IMAGE_VIEW_TYPE_2D_ARRAY && b->layers >= 6 && b->width == b->height &&
        b->cube_ok)
        return vk_image_view(b, want, fmt, lv0, nlv, ly0 + 6 <= b->layers ? ly0 : 0, 6, sw, aspect);
    // a cube read as a cube array of one (BOTW's 64x64 R11G11B10 light probes): it was black
    if (want == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY && (have == VK_IMAGE_VIEW_TYPE_CUBE || have == VK_IMAGE_VIEW_TYPE_2D_ARRAY) &&
        b->layers >= 6 && b->width == b->height && b->cube_ok)
        return vk_image_view(b, want, fmt, lv0, nlv, 0, b->layers / 6 * 6, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_1D_ARRAY && have == VK_IMAGE_VIEW_TYPE_1D)
        return vk_image_view(b, want, fmt, lv0, nlv, 0, 1, sw, aspect);
    static int nlog;
    if (nlog++ < 30) LOG("[tex] type mismatch: want %d have %d (%ux%ux%u target %u fmt %#x layers %u)\n", want, have, t->width,
                         t->height, t->depth, t->target, t->format, b->layers);
    return vk_dummy_view(want_textype);
}

// 1x1 black textures for unbound slots, per type
VkImageView vk_dummy_view(int textype) {
    static TexBackend dummies[10];
    static VkImageView views[10];
    if (textype < 0 || textype >= 10) textype = TEXTYPE_2D;
    if (views[textype]) return views[textype];
    TexBackend *b = &dummies[textype];
    VkImageViewType vt = view_type_for(textype);
    bool cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    if (textype == TEXTYPE_2D_MS) {
        VkImageFormatProperties props;
        VK_CHECK(vkGetPhysicalDeviceImageFormatProperties(g_vk.phys, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
                  VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, &props));
        // A sampler2DMS descriptor must have a genuinely multisampled view, even for an unbound slot.
        for (unsigned n = 2; n <= 64; n *= 2)
            if (props.sampleCounts & n) { samples = (VkSampleCountFlagBits)n; break; }
        if (samples == VK_SAMPLE_COUNT_1_BIT) FATAL("GPU has no multisampled RGBA8 sampled-image support\n");
    }
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                            .imageType = vt == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D
                                       : vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = cube ? 6 : 1,
                            .samples = samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_COLOR_BIT);
    VkClearColorValue zero = {{0, 0, 0, 0}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, cube ? 6 : 1};
    rec_CmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    b->format = VK_FORMAT_R8G8B8A8_UNORM;
    b->samples = samples;
    b->levels = 1;
    b->layers = cube ? 6 : 1;
    views[textype] = vk_image_view(b, vt, b->format, 0, 1, 0, cube ? 6 : 1, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
    return views[textype];
}

// ================================================================== samplers
static VkCompareOp compare_op(uint32_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

// Video > Anisotropic filtering (g_settings.anisotropy): 0 keeps the game's own max anisotropy (the console's look);
// 2x .. 16x override it on texture samplers that filter linearly between mip levels or within one (ground, walls,
// paths at a distance). Left alone: point-filtered samplers (pixel-exact data, some UI), samplers without mipmaps (the
// UI, render targets read back), ones clamped to one mip level (BOTW reads its bloom and blur chains that way) and
// depth-comparison ones (shadow maps). And whatever the sampler (aniso_ok false, exec.c texture_info): textures with
// one mip level - BOTW reads its render targets with samplers allowing the whole mip chain, and filtered that way
// they put stepped light outlines along edges (around Link's bow and quiver most) - and the blended draws:
// particles, effects, decals, whose quads' square edges the wider footprint brought out (floating dust as small
// squares). Both the worse the higher the setting.
static float sampler_aniso(const NvnSamplerDesc *d, bool aniso_ok) {
    float game = d->max_aniso > 1 ? fminf(d->max_aniso, 16) : 1;
    int a = g_settings.anisotropy;
    if (a <= 0 || a > 4 || !g_vk.feat_aniso || !aniso_ok) return game;
    if (d->compare_mode || d->mag_filter != 1 || (d->min_filter != 3 && d->min_filter != 5)) return game;
    if (d->lod_max - d->lod_min < 0.5f) return game;
    return fminf((float)(1 << a), g_vk.props.limits.maxSamplerAnisotropy);
}

// Video > Texture sharpness. The caller (exec.c) asks for it only for the game's own textures, not for those the GPU
// draws (#1357): Vulkan adds a sampler's bias to explicit-level lookups too, and BOTW reads the mip chains it renders
// (the scene's luminance for the exposure, the blurred captures, the reflection cube maps) by level, so with Ultra
// they read the wrong level and Link, NPCs and fog changed brightness and colour with the camera.
float vk_user_lod_bias(const NvnSamplerDesc *d) {
    if (d->min_filter <= 1 || d->compare_mode) return 0.0f;
    if (g_settings.tex_lod_bias == TEX_LOD_SHARP) return -0.5f;
    if (g_settings.tex_lod_bias == TEX_LOD_SHARPER) return -1.0f;
    if (g_settings.tex_lod_bias == TEX_LOD_ULTRA) return -1.5f;
    return 0.0f;
}

// One VkSampler per distinct setting (pool entries repeat the same few hundred), so a change of the anisotropy makes
// new ones without destroying samplers that submitted work may still use.
static struct { NvnSamplerDesc key; VkSampler s; } *g_samplers;
static int g_nsamplers, g_cap_samplers;
static pthread_mutex_t g_sampler_lock = PTHREAD_MUTEX_INITIALIZER;

static VkSampler sampler_create(const NvnSamplerDesc *d, float aniso);

VkSampler vk_sampler(NvnSamplerDesc *d, bool aniso_ok, float user_bias, float bias) {
    float an = sampler_aniso(d, aniso_ok);
    // (Texture sharpness with Anisotropic filtering: anisotropy already keeps the detail of surfaces seen at an angle,
    // the level chosen by the footprint's short side, and a negative bias on top samples that side too coarsely:
    // single-texel grain at the angles, ground and walls at the sides of the view, worst on rain-wet stone, where the
    // wet lighting turns the grain into specks (#1335). Above 2x the bias goes no lower than -0.5 per doubling past
    // 2x: 4x -1.0, 8x and 16x -0.5. SAVAGEWIND_FULL_LOD_BIAS=1: the full bias with any anisotropy)
    static int full_bias = -1;
    if (full_bias < 0) full_bias = getenv("SAVAGEWIND_FULL_LOD_BIAS") != NULL;
    if (user_bias < 0 && !full_bias && an > 2) user_bias = fmaxf(user_bias, an >= 8 ? -0.5f : -1.0f);
    float total_bias = bias + user_bias;
    if (d->min_filter <= 1) total_bias = 0;  // (no mip levels: nothing to bias)
    int k = aniso_ok ? 1 : 0;
    void **slot = total_bias != 0 ? &d->backend_bias[k] : aniso_ok ? &d->backend : &d->backend_plain;
    float *slot_aniso = total_bias != 0 ? &d->backend_bias_aniso[k] : aniso_ok ? &d->backend_aniso : &d->backend_plain_aniso;
    if (*slot && *slot_aniso == an && (total_bias == 0 || d->backend_bias_lod[k] == total_bias)) return (VkSampler)*slot;
    NvnSamplerDesc key = *d;
    key.backend = key.backend_plain = key.backend_bias[0] = key.backend_bias[1] = NULL;
    key.backend_aniso = an, key.backend_plain_aniso = 0;
    key.backend_bias_aniso[0] = key.backend_bias_aniso[1] = key.backend_bias_lod[0] = key.backend_bias_lod[1] = 0;
    key.lod_bias += total_bias;
    pthread_mutex_lock(&g_sampler_lock);
    VkSampler s = VK_NULL_HANDLE;
    for (int i = 0; i < g_nsamplers && !s; i++)
        if (!memcmp(&g_samplers[i].key, &key, sizeof key)) s = g_samplers[i].s;
    bool found = s != VK_NULL_HANDLE;
    // maxSamplerAllocationCount (4000 on Intel's Windows driver, the spec's minimum) counts every VkSampler alive;
    // keep some for the rest of the renderer (imgui, FidelityFX, the default samplers). Past it, or when the driver
    // refuses one (#239: -2 on an Intel Iris Xe), the closest existing sampler stands in rather than ending the game.
    uint32_t limit = g_vk.props.limits.maxSamplerAllocationCount;
    bool full = limit > 256 && (uint32_t)g_nsamplers >= limit - 128;
    static int test_max = -1;  // SAVAGEWIND_VK_MAX_SAMPLERS=<n>: the game's samplers stop at n (tests of the reuse)
    if (test_max < 0) test_max = getenv("SAVAGEWIND_VK_MAX_SAMPLERS") ? atoi(getenv("SAVAGEWIND_VK_MAX_SAMPLERS")) : 0;
    if (test_max > 0 && g_nsamplers >= test_max) full = true;
    if (!found && !full) s = sampler_create(&key, an);
    if (!s) {
        int best = -1, best_score = -1;
        for (int i = 0; i < g_nsamplers; i++) {
            const NvnSamplerDesc *k = &g_samplers[i].key;
            int score = (k->compare_mode == d->compare_mode) * 8 + (k->min_filter == d->min_filter) * 4 +
                        (k->mag_filter == d->mag_filter) * 2 + (k->wrap[0] == d->wrap[0] && k->wrap[1] == d->wrap[1]);
            if (score > best_score) best_score = score, best = i;
        }
        s = best >= 0 ? g_samplers[best].s : vk_default_sampler(d->mag_filter == 1);
        static bool logged;
        if (!logged) {
            logged = true;
            LOG("[vk] sampler %s (%d made, driver limit %u): reusing the closest one from now on\n",
                full ? "limit reached" : "creation failed", g_nsamplers, limit);
        }
        pthread_mutex_unlock(&g_sampler_lock);
        *slot = (void *)s;
        *slot_aniso = an;
        if (total_bias != 0) d->backend_bias_lod[k] = total_bias;
        return s;
    }
    if (!found) {
        int made = g_nsamplers + 1;  // (the count in players' logs: #239)
        if (made == 1 || made == 64 || made == 256 || made == 1024 || made == 2048)
            LOG("[vk] samplers: %d (driver limit %u)\n", made, limit);
        if (g_nsamplers == g_cap_samplers) {
            g_cap_samplers = g_cap_samplers ? g_cap_samplers * 2 : 256;
            g_samplers = realloc(g_samplers, g_cap_samplers * sizeof *g_samplers);
        }
        g_samplers[g_nsamplers].key = key;
        g_samplers[g_nsamplers++].s = s;
        static int log = -1;
        if (log < 0) log = getenv("SAVAGEWIND_LOG_SAMPLERS") != NULL;
        if (log) LOG("[sampler] #%d min %u mag %u wrap %u %u cmp %u lod %.2f..%.2f bias %.2f aniso game %.0f -> %.0f\n",
                     g_nsamplers, d->min_filter, d->mag_filter, d->wrap[0], d->wrap[1], d->compare_mode, d->lod_min,
                     d->lod_max, d->lod_bias, d->max_aniso, an);
    }
    pthread_mutex_unlock(&g_sampler_lock);
    *slot = (void *)s;
    *slot_aniso = an;
    if (total_bias != 0) d->backend_bias_lod[k] = total_bias;
    return s;
}

static VkSampler sampler_create(const NvnSamplerDesc *d, float aniso) {
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = d->mag_filter == 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    uint32_t mf = d->min_filter;
    si.minFilter = (mf == 1 || mf == 3 || mf == 5) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mf == 4 || mf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    VkSamplerAddressMode modes[3];
    bool border = false;
    for (int i = 0; i < 3; i++) {
        switch (d->wrap[i]) {
        case 0: case 7: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case 1: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT; break;
        case 2: case 3: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE; break;
        case 4: case 5: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; border = true; break;
        case 6: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        default: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }
    si.addressModeU = modes[0]; si.addressModeV = modes[1]; si.addressModeW = modes[2];
    si.minLod = d->lod_min;
    si.maxLod = d->lod_max > 1000 ? VK_LOD_CLAMP_NONE : d->lod_max;
    if (mf <= 1) si.maxLod = si.minLod + 0.25f;  // not mipmapped: stay on the base level
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    static float max_bias;
    if (!max_bias) {
        VkPhysicalDeviceProperties pp;
        vkGetPhysicalDeviceProperties(g_vk.phys, &pp);
        max_bias = pp.limits.maxSamplerLodBias;
    }
    si.mipLodBias = fmaxf(-max_bias, fminf(max_bias, d->lod_bias));
    if (aniso > 1) { si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = aniso; }
    static float lodmin = -1;
    if (lodmin < 0) lodmin = getenv("SAVAGEWIND_LOD_MIN") ? (float)atof(getenv("SAVAGEWIND_LOD_MIN")) : 0;
    if (lodmin > 0 && mf > 1) si.minLod = fmaxf(si.minLod, lodmin);
    static int stest = -1;
    if (stest < 0) stest = getenv("SAVAGEWIND_SAMPLER_TEST") != NULL;
    if (stest && mf > 1) { si.minLod = 0; si.maxLod = VK_LOD_CLAMP_NONE; si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = 16; }
    if (d->compare_mode) {
        si.compareEnable = VK_TRUE;
        si.compareOp = getenv("SAVAGEWIND_NO_SHADOW") ? VK_COMPARE_OP_ALWAYS : compare_op(d->compare_func);
    }
    VkSamplerCustomBorderColorCreateInfoEXT cb = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    if (border) {
        const float *c = d->border;
        if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 0) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (c[0] == 1 && c[1] == 1 && c[2] == 1 && c[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (g_vk.custom_border) {
            memcpy(cb.customBorderColor.float32, c, 16);
            si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            si.pNext = &cb;
        } else si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    VkSampler s;
    VkResult r = vkCreateSampler(g_vk.dev, &si, NULL, &s);
    if (r == VK_ERROR_DEVICE_LOST) VK_CHECK(r);
    if (r != VK_SUCCESS) {  // (vk_sampler reuses another one)
        static int logged;
        if (logged++ < 3) LOG("[vk] vkCreateSampler failed: %d (border %d, aniso %.0f, compare %u)\n", r, border, aniso,
                              d->compare_mode);
        return VK_NULL_HANDLE;
    }
    return s;
}

// An enlarged font sheet (Gameplay > Sharper text): the game samples its fonts without mip levels, these have some.
// Biased half a level toward the larger ones: the redrawn letters' edges stay crisp where text is drawn a little smaller
// than a level (tried in game at 1440p: 0 is softer, -1 may shimmer when text moves).
VkSampler vk_text_sampler(void) {
    static VkSampler s;
    if (!s) {
        VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                                  .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
                                  .mipLodBias = -0.5f,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = VK_LOD_CLAMP_NONE};
        VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s));
    }
    return s;
}

VkSampler vk_default_sampler(bool linear) {
    static VkSampler s[2];
    if (!s[linear]) {
        VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                  .magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                  .minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                                  .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                  .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f};
        VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s[linear]));
    }
    return s[linear];
}
