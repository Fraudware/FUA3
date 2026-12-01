// Vulkan textures: NVN formats, images, change-detected uploads from guest memory, views and samplers
// (counterpart of the texture half of metal.m and the view helpers of renderer.m).
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "../rqueue.h"
#include "vk.h"
#include "record.h"
#include "../astc.h"
#include "../tex_hash.h"
#include "../renderer.h"
#include "../texpatch.h"

// Button prompts per player (MUA3): a texture one player's HUD draws (TexBackend.tp_want, set by cmdbuf.c when the
// game binds it) shows that player's controller set; the rest follow the controller in use (texpatch_generation)
extern void texpatch_force_set(int set);  // (runtime/las/host.c: -1 = the controller in use)
static uint32_t tp_gen_of(const TexBackend *b) {
    return b->tp_want >= 1 && b->tp_want <= 3 ? (uint32_t)(b->tp_want - 1) : texpatch_generation();
}
static void tp_apply(const TexBackend *b, uint32_t lv, uint8_t *blocks, uint32_t w, uint32_t h, uint32_t row) {
    bool own = b->tp_want >= 1 && b->tp_want <= 3;
    if (own) texpatch_force_set(b->tp_want - 1);
    texpatch_apply(b->tp - 1, lv, blocks, w, h, row);
    if (own) texpatch_force_set(-1);
}

// ================================================================== formats
typedef struct { VkFormat vf; uint8_t expand_rgb, alpha_one; } VkFmt;

// DEPTH24_STENCIL8 as itself where the GPU has it for everything the game does with depth (NVIDIA, Intel): half the
// bytes of D32_SFLOAT_S8_UINT (4 instead of 8 per pixel) for every depth test, clear and copy - the game copies its
// full-size depth twice a frame. AMD has no D24S8 attachments: D32S8 there (and on Metal). LARECOMP_VK_D24=0: D32S8.
static VkFormat depth24_stencil8(void) {
    static VkFormat f;
    if (!f) {
        const char *e = getenv("LARECOMP_VK_D24");
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, VK_FORMAT_D24_UNORM_S8_UINT, &p);
        VkFormatFeatureFlags want = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                    VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        bool ok = (p.optimalTilingFeatures & want) == want && !(e && !atoi(e));
        f = ok ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
        LOG("[vk] depth24 stencil8: %s\n", ok ? "D24_UNORM_S8_UINT" : "D32_SFLOAT_S8_UINT");
    }
    return f;
}

static VkFmt fmt_of(uint32_t f);
VkFormat vk_texel_format(uint32_t nvn) { return fmt_of(nvn).vf; }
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
    case 0x35: return (VkFmt){depth24_stencil8()};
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
    // 0x4C = signed RGTC2; LARECOMP_BC5_UNORM=1 decodes it unsigned (see metal.m / notes/PLAN.md)
    case 0x4C: {
        static int unorm = -1;  // (per texture lookup: getenv scans the environment, notably on Windows)
        if (unorm < 0) unorm = getenv("LARECOMP_BC5_UNORM") != NULL;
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

// (shader preparation) the format and aspects an image of this NVN format gets as a render target
// (create_backend_image: a format the device can't sample becomes RGBA8; compressed formats are never targets)
VkFormat vk_image_format(uint32_t nvn, VkImageAspectFlags *aspect) {
    VkFormat vf = vk_format(nvn);
    if (!format_supports(vf, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) vf = VK_FORMAT_R8G8B8A8_UNORM;
    if (aspect) *aspect = renderer_format_is_depth(nvn) ? aspect_of(nvn) : VK_IMAGE_ASPECT_COLOR_BIT;
    return vf;
}

// ================================================================== output resolution / per-frame clears
// Same rules as metal.m (see the comments there).
static float g_rs_x = 1, g_rs_y = 1;   // the render scale: what the frame is drawn at
static float g_al_x = 1, g_al_y = 1;   // the allocation scale: the size of scalable textures (Dynamic: the frame uses a part)
void renderer_get_scale(float *sx, float *sy) { *sx = g_rs_x; *sy = g_rs_y; }
void renderer_set_scale(float sx, float sy) { g_rs_x = sx; g_rs_y = sy; }
void renderer_set_alloc_scale(float ax, float ay) { g_al_x = ax; g_al_y = ay; }
// The part of a scalable texture its contents occupy (Dynamic: the render scale over the allocation scale; 1 otherwise).
void renderer_texture_fraction(NvnTexture *t, float *fx, float *fy) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    *fx = *fy = 1;
    if (b && b->scalable && b->ax > 0 && b->ay > 0) { *fx = b->sx / b->ax; *fy = b->sy / b->ay; }
}
uint64_t renderer_present_count(void);

// The game's ambient occlusion stays at the Switch's size (issue #356): see metal.m tex_guest_sized_ao.
static bool tex_guest_sized_ao(const NvnTexture *t) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_AO_SCALED") != NULL;
    if (off) return false;
    return t->format == 0x1 || (t->format == 0x35 && t->width <= 480);  // R8 unorm / D24S8, 16:9 (checked by the caller)
}

static bool tex_scalable(const NvnTexture *t) {
    static int off = -1;  // (per texture lookup: cached)
    if (off < 0) off = getenv("LARECOMP_NO_SCALE") != NULL;
    if (off) return false;
    if (t->target != 1 || t->samples > 1 || !(t->flags & 8) || t->width < 32 || t->height < 16) return false;
    float a = (float)t->width / (float)t->height;
    if (!(a > 1.74f && a < 1.81f)) return false;  // 16:9 (1920x1080 and its fractions, 704x396, 60x33...)
    return !tex_guest_sized_ao(t);
}

bool renderer_texture_first_write(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    extern uint64_t renderer_exec_frame(void);
    uint64_t total_frames = renderer_exec_frame();  // (the frame being translated)
    if (!b || !b->presented || (b->sx == b->sy) || b->touched_frame == total_frames + 1) return false;
    b->touched_frame = total_frames + 1;
    return true;
}

static uint32_t g_level_gen = 1;
void vk_level_change_check(void) {
    extern const char *game_level_name(void);
    static char last[64];
    const char *lv = game_level_name();
    if (strncmp(lv, last, sizeof last - 1) != 0) {
        strlcpy(last, lv, sizeof last);
        if (!strncmp(lv, "TelephoneBox", 12) || getenv("LARECOMP_CLEAR_ALL_LEVELS")) g_level_gen++;
    }
}

bool renderer_texture_frame_fresh(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    extern uint64_t renderer_exec_frame(void);
    uint64_t total_frames = renderer_exec_frame();  // (the frame being translated)
    if (!b || !b->scalable || b->frame_cleared == total_frames + 1) return false;
    // LARECOMP_NO_FRAME_CLEAR skips the clear only while the contents cover the whole target: below 1x a frame draws
    // into part of it, and the rest would show what an earlier frame left there (issue #205: the upper part flickered)
    // (Dynamic: the contents cover the whole target only at the factor 1 - its render scale is the allocation's)
    if (g_vk.no_frame_clear && b->sx >= 1.0f && b->sy >= 1.0f && b->sx >= b->ax && b->sy >= b->ay) return false;
    b->frame_cleared = total_frames + 1;
    return true;
}

bool renderer_texture_level_fresh(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    static int keep = -1;
    if (keep < 0) keep = getenv("LARECOMP_KEEP_TARGETS") != NULL;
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
    if (b && b->scalable) { *sx = b->sx; *sy = b->sy; }
    else if (b && b->up_state == 3) { *sx = 2; *sy = 2; }  // (texture upscaling: shaders still see the game's size)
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
typedef struct { VkImage img; VmaAllocation mem; VkImageView view; VkBuffer buf; VkDeviceMemory bmem; uint64_t seq; } Dead;
static Dead *dead;
static int ndead, cap_dead;
static void views_forget(TexBackend *b);

void vk_collect_dead(void) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < ndead; i++) {
        if (dead[i].seq > done) { dead[k++] = dead[i]; continue; }
        if (dead[i].view) vkDestroyImageView(g_vk.dev, dead[i].view, NULL);
        else if (dead[i].buf) { vkDestroyBuffer(g_vk.dev, dead[i].buf, NULL); vkFreeMemory(g_vk.dev, dead[i].bmem, NULL); }
        else vmaDestroyImage(g_vk.vma, dead[i].img, dead[i].mem);
    }
    ndead = k;
}

// The sRGB / UNORM counterpart of a colour format (VK_FORMAT_UNDEFINED: none). (g_vk.lean_usage format lists)
static VkFormat srgb_twin(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK;
    case VK_FORMAT_BC2_SRGB_BLOCK: return VK_FORMAT_BC2_UNORM_BLOCK;
    case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK;
    case VK_FORMAT_BC3_SRGB_BLOCK: return VK_FORMAT_BC3_UNORM_BLOCK;
    case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_BC7_SRGB_BLOCK;
    case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_BC7_UNORM_BLOCK;
    default:
        if (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK)  // (UNORM, SRGB alternate)
            return (f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) & 1 ? f - 1 : f + 1;
        return VK_FORMAT_UNDEFINED;
    }
}

VkFormat vk_view_format(TexBackend *b, VkFormat want) {
    if (b && b->up_state == 3) {  // (an upscaled texture, BC1 or BC3 now: a view keeps the colour space the game asked for)
        bool srgb = want >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && want <= VK_FORMAT_BC3_SRGB_BLOCK && ((want - VK_FORMAT_BC1_RGB_UNORM_BLOCK) & 1);
        VkFormat unorm = (VkFormat)(b->format - ((b->format - VK_FORMAT_BC1_RGB_UNORM_BLOCK) & 1));
        return (VkFormat)(unorm + (srgb ? 1 : 0));
    }
    if (!b || !b->nview_fmt || want == b->format) return want;
    for (int i = 0; i < b->nview_fmt; i++) if (b->view_fmt[i] == want) return want;
    static int nlog;
    if (nlog++ < 10) LOG("[vk] lean usage: view format %d of an image of format %d refused (its own instead)\n", want, b->format);
    return b->format;
}

static void create_image(NvnTexture *t, TexBackend *b) {
    VkFmt mf = fmt_of(t->format);
    b->ax = b->scalable ? g_al_x : 1;
    b->ay = b->scalable ? g_al_y : 1;
    b->sx = b->scalable ? g_rs_x : 1;
    b->sy = b->scalable ? g_rs_y : 1;
    uint32_t tw = t->width ? t->width : 1, th = t->height ? t->height : 1;
    if (t->target == 10) tw = th = 1;  // buffer textures hold no image (MUA3: up to 2 million texels wide, far past the limit)
    if (b->scalable) {
        tw = (uint32_t)lroundf(tw * b->ax); th = (uint32_t)lroundf(th * b->ay);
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
    if (!format_supports(vf, need)) {
        bool astc = vf >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && vf <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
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
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (depthfmt) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else if (format_supports(vf, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    // SwitchRecomp: images a compute shader writes (NVN_TEXTURE_FLAGS_IMAGE; volumes: MUA3's fog)
    if (!depthfmt && ((t->flags & 4) || type == VK_IMAGE_TYPE_3D) && format_supports(vf, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageCreateFlags flags = 0;
    if (!depthfmt) flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;  // format views (NVN texture views, raw sRGB views)
    if (type == VK_IMAGE_TYPE_2D && layers >= 6 && tw == th && samples == 1) flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    // g_vk.lean_usage (integrated GPUs): colour images may only be viewed as their own format and its sRGB / UNORM
    // twin, listed in a VkImageFormatListCreateInfo (no twin: not mutable at all). Mesa's AMD / Intel drivers keep
    // DCC / CCS compression for such images; with MUTABLE_FORMAT and no list they turn it off. Views in any other
    // format fall back to the image's own (vk_view_format, logged).
    VkImageFormatListCreateInfo fl = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    b->nview_fmt = 0;
    if (!depthfmt && g_vk.lean_usage) {
        VkFormat twin = srgb_twin(vf);
        b->view_fmt[0] = vf;
        b->view_fmt[1] = twin;
        b->nview_fmt = twin != VK_FORMAT_UNDEFINED ? 2 : 1;
        if (b->nview_fmt == 1) flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        else fl.viewFormatCount = 2, fl.pViewFormats = b->view_fmt;
    }
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = fl.viewFormatCount ? &fl : NULL,
                            .flags = flags, .imageType = type, .format = vf,
                            .extent = {tw, th, depth}, .mipLevels = levels, .arrayLayers = layers,
                            .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkResult r = vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL);
    if (r != VK_SUCCESS) {
        // (the Vulkan side too: a driver can refuse a format / usage / tiling combination with "out of device memory",
        // issue #45 - a GTX 1060 failing a 1920x1080 image with plenty of memory free)
        LOG("[vk] image creation failed (%d): nvn fmt %#x %ux%ux%u target %u - vk format %d, usage %#x, flags %#x, "
            "%u levels, %u layers, %u samples\n", r, t->format, t->width, t->height, t->depth, t->target, ci.format,
            ci.usage, ci.flags, ci.mipLevels, ci.arrayLayers, (unsigned)ci.samples);
        vk_log_memory("image creation failed");
        ci.format = vf = VK_FORMAT_R8G8B8A8_UNORM;
        ci.pNext = NULL;  // (g_vk.lean_usage: the fallback image is mutable as before, no format list)
        ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        b->nview_fmt = 0;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.flags &= ~VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
        depthfmt = false;
    }
    b->format = vf;
    b->width = tw; b->height = th; b->depth = depth; b->layers = layers; b->levels = levels; b->samples = samples;
    b->aspect = depthfmt ? aspect_of(t->format) : VK_IMAGE_ASPECT_COLOR_BIT;
    b->base_type = type == VK_IMAGE_TYPE_1D ? (layers > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                 : type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                 : t->target == 8 ? VK_IMAGE_VIEW_TYPE_CUBE : t->target == 9 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                 : layers > 1 || t->target == 4 || t->target == 6 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vk_image_init_layout(vk_upload_cmd(), b->image, b->aspect);
    // New depth / stencil images start zeroed. The game builds its depth pyramid with depth-only copies, so the stencil
    // of those images was never written: whatever the memory held, different per image and per run, then failed or
    // passed the depth-of-field passes' stencil test in patches (flicker that came and went between runs, every other
    // frame, below 1x internal resolution).
    // Scalable colour targets too (as Metal's, metal.m clear_new_target): Dynamic resolution draws into their top-left
    // part only, and the game's blurs sample a few texels past it, where a new image holds whatever its memory held -
    // NaN / infinity in a float target among it, which the bloom chain spreads and keeps (a pure green band down the
    // right edge, issue #205; every window resize reallocates these images). Copies into them write only the contents'
    // part, and with LARECOMP_NO_FRAME_CLEAR the per-frame clear is skipped. LARECOMP_NEW_TARGET_FILL=<r>,<g>,<b>,<a>
    // (test): that colour instead of zeros.
    bool clear_color = !depthfmt && b->scalable && (ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    if (depthfmt || clear_color) {
        VkCommandBuffer cb = vk_upload_cmd();
        VkImageSubresourceRange rg = {b->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        if (depthfmt) {
            VkClearDepthStencilValue zero = {0.0f, 0};
            rec_CmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        } else {
            static int fill = -1;
            static VkClearColorValue fc;
            if (fill < 0) {
                const char *e = getenv("LARECOMP_NEW_TARGET_FILL");
                float *c = fc.float32;
                fill = e && sscanf(e, "%f,%f,%f,%f", &c[0], &c[1], &c[2], &c[3]) == 4;
            }
            VkClearColorValue zero = {{0}};
            rec_CmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, fill ? &fc : &zero, 1, &rg);
        }
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        rec_CmdPipelineBarrier2(cb, &di);
    }
}

static void defer(Dead d) {
    if (ndead == cap_dead) { cap_dead = cap_dead ? cap_dead * 2 : 256; dead = realloc(dead, cap_dead * sizeof *dead); }
    d.seq = vk_pending_seq();
    dead[ndead++] = d;
}

void vk_defer_image(VkImage img, VmaAllocation mem) { defer((Dead){.img = img, .mem = mem}); }
void vk_defer_view(VkImageView v) { defer((Dead){.view = v}); }
void vk_defer_buffer(VkBuffer b, VkDeviceMemory m) { defer((Dead){.buf = b, .bmem = m}); }  // (raw memory, not VMA)

void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv);  // (exec.c: LARECOMP_VK_DEVLOST_TRACE)

static uint32_t level_w(const TexBackend *b, uint32_t lv) { uint32_t v = b->width >> lv; return v ? v : 1; }
static uint32_t level_h(const TexBackend *b, uint32_t lv) { uint32_t v = b->height >> lv; return v ? v : 1; }

static void destroy_image(TexBackend *b) {
    views_forget(b);
    if (b->image || b->mem) defer((Dead){.img = b->image, .mem = b->mem});  // (never the same allocation twice)
    b->image = VK_NULL_HANDLE;
    b->mem = VK_NULL_HANDLE;
}

// Live game textures: an in-place reboot (vk_textures_reset) destroys them all.
static NvnTexture **g_live;
static int g_nlive, g_cap_live;
static void live_add(NvnTexture *t, TexBackend *b) {
    if (g_nlive == g_cap_live) { g_cap_live = g_cap_live ? g_cap_live * 2 : 1024; g_live = realloc(g_live, g_cap_live * sizeof *g_live); }
    g_live[g_nlive++] = t;
    b->reg = g_nlive;
}
static void live_remove(TexBackend *b) {
    if (!b->reg) return;
    NvnTexture *last = g_live[--g_nlive];
    g_live[b->reg - 1] = last;
    if (last->backend) ((TexBackend *)last->backend)->reg = b->reg;
    b->reg = 0;
}

static TexBackend *tex_backend(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (b) {
        if (b->scalable && (b->ax != g_al_x || b->ay != g_al_y)) {  // output resolution changed: reallocate
            // SwitchRecomp: the old picture is scaled into the new image, not lost: the pause screen shows the scene
            // drawn before pausing from such a target and draws it no more, so a new size while paused went black.
            // Colour targets only (depth is drawn again before it is read); the drawn part of each image (dynamic size).
            VkImage old = b->image; VmaAllocation om = b->mem;
            uint32_t ow = b->width, oh = b->height, olayers = b->layers ? b->layers : 1;
            float ofx = b->ax > 0 ? b->sx / b->ax : 1, ofy = b->ay > 0 ? b->sy / b->ay : 1;
            views_forget(b);
            b->image = VK_NULL_HANDLE; b->mem = VK_NULL_HANDLE;
            create_image(t, b);
            bool depth = renderer_format_is_depth(t->format);
            static int keep = -1;
            if (keep < 0) keep = !getenv("SWR_LAS_NO_RESIZE_KEEP");
            if (keep && old && b->image && !depth && t->target == 1 && b->samples <= 1 &&
                format_supports(b->format, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
                float nfx = b->ax > 0 ? b->sx / b->ax : 1, nfy = b->ay > 0 ? b->sy / b->ay : 1;
                int sw = (int)lroundf(ow * ofx), sh = (int)lroundf(oh * ofy), dw = (int)lroundf(b->width * nfx), dh = (int)lroundf(b->height * nfy);
                uint32_t nl = olayers < (b->layers ? b->layers : 1) ? olayers : (b->layers ? b->layers : 1);
                if (sw > 0 && sh > 0 && dw > 0 && dh > 0) {
                    vk_end_pass();
                    VkCommandBuffer cb = vk_cmd();
                    vk_full_barrier(cb);
                    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, nl}, .srcOffsets = {{0, 0, 0}, {sw, sh, 1}},
                                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, nl}, .dstOffsets = {{0, 0, 0}, {dw, dh, 1}}};
                    bool lin = format_supports(b->format, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
                    rec_CmdBlitImage(cb, old, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
                    vk_full_barrier(cb);
                }
            }
            if (old || om) defer((Dead){.img = old, .mem = om});
        }
        return b;
    }
    vk_collect_dead();
    b = calloc(1, sizeof *b);
    b->scalable = tex_scalable(t);
    {   // SwitchRecomp: the render targets that stay at the Switch's size (not 16:9), once per size and format, for
        // finding off-screen targets (the pause screen's character models) that would look soft at 4K
        static uint64_t seen[96]; static int nseen;
        if (!b->scalable && (t->flags & 8) && t->target == 1 && t->width >= 64 && nseen < 96) {
            uint64_t key = (uint64_t)t->width << 40 | (uint64_t)t->height << 16 | t->format;
            int k = 0; while (k < nseen && seen[k] != key) k++;
            if (k == nseen) { seen[nseen++] = key; LOG("[scale] render target kept at Switch size: %ux%u format %#x%s (frame %llu)\n",
                t->width, t->height, t->format, renderer_format_is_depth(t->format) ? " (depth)" : "", (unsigned long long)renderer_present_count()); }
        }
    }
    create_image(t, b);
    t->backend = b;
    live_add(t, b);
    return b;
}

void backend_texture_destroyed(NvnTexture *t) {
    TexBackend *b = t->backend;
    if (b) {
        extern void vk_alias_texture_destroyed(NvnTexture *t);  // (exec.c copy aliases: a source's contents handed over)
        vk_alias_texture_destroyed(t);
        extern void vk_tex_upscale_forget(TexBackend *b);
        vk_tex_upscale_forget(b);
        live_remove(b);
        destroy_image(b);
        free(b->pending_rgba);
        free(b);
    }
    t->backend = NULL;
}

// Reboot (device.c backend_reset; GPU idle): every game texture and its views go.
void vk_textures_reset(void) {
    int n = g_nlive;
    extern void vk_alias_reset(void);
    vk_alias_reset();
    while (g_nlive > 0) backend_texture_destroyed(g_live[g_nlive - 1]);
    vk_collect_dead();
    LOG("[vk] reboot: %d textures released\n", n);
}

// ================================================================== uploads (same change detection as metal.m)
static uint64_t full_hash_budget, full_hash_budget_frame;
uint64_t g_tex_up_cum_ns, g_tex_up_cum_bytes;  // (exec.c [hitch] lines) render-thread texture upload time and bytes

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

static uint64_t fnv_sample(const uint8_t *p, uint64_t n) {
    uint64_t h = 1469598103934665603ull;
    uint64_t step = n > 4096 ? n / 4096 : 1;
    for (uint64_t i = 0; i < n; i += step) { h ^= p[i]; h *= 1099511628211ull; }
    return h ^ n;
}

static pthread_mutex_t pending_lock = PTHREAD_MUTEX_INITIALIZER;

static void upload_pending(TexBackend *b) {
    pthread_mutex_lock(&pending_lock);
    void *px = b->pending_rgba;
    uint32_t w = b->pending_w, h = b->pending_h, stride = b->pending_stride, uv_off = b->pending_uv_off;
    bool nv12 = b->pending_nv12;
    b->pending_rgba = NULL;
    pthread_mutex_unlock(&pending_lock);
    if (!px) return;
    if (nv12) { vk_convert_nv12(b, px, w, h, stride, uv_off); free(px); return; }
    if (w > b->width) w = b->width;
    if (h > b->height) h = b->height;
    VkSpan s = vk_transient_copy(px, (uint64_t)stride * h, 16);
    free(px);
    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = stride / 4,
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    VkCommandBuffer cb = vk_upload_cmd();
    vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
}

uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn, prof_tex_watch_skips;
uint64_t prof_tex_partial, prof_tex_partial_bytes;
static void upload_texture(NvnTexture *t, TexBackend *b) {
    if (!t->addr || t->target == 10) return;
    uint64_t frame = vk_frame_counter();
    if (b->uploaded && b->checked_frame == frame) return;
    if (b->uploaded && !b->dynamic && ((frame + ((uintptr_t)b >> 6)) & 7)) return;
    const FormatInfo *fi = t->layout.fmt;
    if (!fi || !fi->bpb) return;
    VkFmt mf = fmt_of(t->format);
    uint64_t total = tegra_total_size(&t->layout);
    b->checked_frame = frame;
    prof_tex_checks++;
    if (t->flags & 0x10) b->dynamic = true;
    if (full_hash_budget_frame != frame) { full_hash_budget_frame = frame; full_hash_budget = 4 << 20; }
    const uint8_t *mem = (const uint8_t *)swr_las_pointer(t->addr);
    static int always_full = -1;
    if (always_full < 0) always_full = getenv("LARECOMP_TEX_FULLHASH") ? 1 : 0;
    bool full = b->dynamic || !b->uploaded || always_full;
    bool periodic = frame - b->full_frame >= 120 && full_hash_budget >= total;  // (safety net: a full hash now and then)
    if (!full && periodic) { full = true; full_hash_budget -= total; }
    bool identified_now = !b->tp;  // (button prompts / Hero Mode icon: re-uploaded when their look changes)
    if (identified_now) b->tp = texpatch_marker(t);
    bool restyle = b->tp > 0 && b->tp <= TEXPATCH_RECOLOUR_BASE && b->uploaded && b->tp_gen != tp_gen_of(b);
    // The OS's page write tracking (exec.c vk_pages_changed, shared with the vertex cache): texture memory the CPU
    // hasn't written since the last check is not hashed at all (dynamic textures were fully hashed every frame,
    // ~2.4 MB a frame in the overworld). The periodic full hash stays as a safety net. LARECOMP_VK_TEX_WATCH=0: off.
    static int watch = -1;
    if (watch < 0) { const char *e = getenv("LARECOMP_VK_TEX_WATCH"); watch = !e || atoi(e) != 0; }
    uint32_t since = b->wgen; int watched_ch = -1;
    if (watch && !always_full) {
        extern int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);
        uint32_t now = 0;
        int ch = vk_pages_changed(t->addr, total, b->wgen, &now);
        watched_ch = ch;
        if (ch >= 0) {
            b->wgen = now;
            if (!ch && b->uploaded && !restyle) {
                if (!periodic) { prof_tex_watch_skips++; return; }
                if (b->dynamic) full_hash_budget -= total;  // (the others took theirs above)
            }
        }
    }
    // A dynamic texture in plain rows (linear, one level / layer) the game rewrote in part: only the rows over the
    // pages it wrote are copied, no full hash (MUA3's per-frame ~4 MB textures were hashed and copied whole every
    // frame). The hash is left stale, so the periodic full check re-uploads it all now and then. SWR_LAS_TEX_PARTIAL=0: off.
    static int partial_on = -1;
    if (partial_on < 0) { const char *e = getenv("SWR_LAS_TEX_PARTIAL"); partial_on = !e || atoi(e) != 0; }
    if (watched_ch == 1 && b->dynamic && b->uploaded && !periodic && !restyle && b->tp <= 0) {
        static int described;
        extern int vk_pages_written_span(uint64_t addr, uint64_t size, uint32_t since, uint64_t *first, uint64_t *end);
        uint64_t f0 = 0, f1 = 0;
        int np = vk_pages_written_span(t->addr, total, since, &f0, &f1);
        bool lin = (t->flags & 0x10) != 0;
        uint32_t layers0 = t->layout.layers ? t->layout.layers : 1;
        if (described < 8 && np >= 0) {
            described++;
            LOG("[tex] dynamic texture %ux%u fmt %u (%u bytes/block) %s, %u levels, %u layers, %llu KB: %d of %llu pages written (bytes %llu..%llu)\n",
                t->width, t->height, (unsigned)t->format, fi->bpb, lin ? "linear" : "swizzled", t->layout.levels, layers0,
                (unsigned long long)(total >> 10), np, (unsigned long long)((total + 4095) / 4096),
                (unsigned long long)f0, (unsigned long long)f1);
        }
        bool is1d = b->base_type == VK_IMAGE_VIEW_TYPE_1D || b->base_type == VK_IMAGE_VIEW_TYPE_1D_ARRAY;
        if (partial_on && np > 0 && lin && !is1d && t->layout.levels <= 1 && layers0 == 1 && b->depth == 1 && !b->astc_bw &&
            !(mf.expand_rgb && fi->bpb == 3) && b->format == mf.vf && t->stride) {
            // the written pages as runs of rows: one copy region each (MUA3 writes ~50 scattered 4 KB pages a frame)
            extern int vk_pages_written_runs(uint64_t addr, uint64_t size, uint32_t since, uint64_t (*runs)[2], int max_runs);
            static uint64_t runs[64][2];
            int nr = vk_pages_written_runs(t->addr, total, since, runs, 64);
            LevelLayout l = tegra_level(&t->layout, 0);
            uint32_t row = l.wb * fi->bpb, hpx = level_h(b, 0), wpx = level_w(b, 0);
            uint32_t w = l.w < wpx ? l.w : wpx;
            static VkBufferImageCopy rg[64];
            uint32_t ys0[64], ys1[64], rows = 0; int nreg = 0;
            if (nr > 0 && nr <= 64) {
                for (int i = 0; i < nr; i++) {
                    uint32_t y0 = (uint32_t)(runs[i][0] / t->stride), y1 = (uint32_t)((runs[i][1] + t->stride - 1) / t->stride);
                    if (y1 > l.hb) y1 = l.hb;
                    if (nreg && y0 <= ys1[nreg - 1]) { if (y1 > ys1[nreg - 1]) { rows += y1 - ys1[nreg - 1]; ys1[nreg - 1] = y1; } continue; }
                    if (y0 >= y1 || y0 * fi->bh >= hpx) continue;
                    ys0[nreg] = y0; ys1[nreg] = y1; rows += y1 - y0; nreg++;
                }
            }
            if (nreg && (uint64_t)rows * row < total / 2) {
                const uint8_t *src = (const uint8_t *)swr_las_pointer(t->addr) + l.offset;
                VkSpan s = vk_transient((uint64_t)row * rows, 16);
                uint64_t at = 0;
                for (int i = 0; i < nreg; i++) {
                    uint32_t y0 = ys0[i], y1 = ys1[i];
                    for (uint32_t y = y0; y < y1; y++) memcpy(s.ptr + at + (uint64_t)(y - y0) * row, src + (uint64_t)y * t->stride, row);
                    uint32_t py0 = y0 * fi->bh, py1 = y1 * fi->bh; if (py1 > hpx) py1 = hpx;
                    rg[i] = (VkBufferImageCopy){.bufferOffset = s.off + at, .bufferRowLength = l.wb * fi->bw, .bufferImageHeight = (y1 - y0) * fi->bh,
                                                .imageSubresource = {b->aspect, 0, 0, 1}, .imageOffset = {0, (int32_t)py0, 0},
                                                .imageExtent = {w, py1 - py0, 1}};
                    at += (uint64_t)row * (y1 - y0);
                }
                VkCommandBuffer cb = vk_upload_cmd();
                vk_dl_note_upload((void *)b->image, w, hpx, 0);
                rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)nreg, rg);
                b->data_hash ^= 0x5A5A5A5A5A5A5A5Aull;  // (stale on purpose: the next full check uploads all)
                prof_tex_partial++; prof_tex_partial_bytes += at;
                extern void slow_note_upload(uint64_t bytes);
                slow_note_upload(at);
                return;
            }
        }
    }
    bool fast = tex_fast_hash();  // (runtime/nvn/tex_hash.h; LARECOMP_TEX_FASTHASH=0: the previous hashes)
    if (!full && !restyle) {
        prof_tex_samples++;
        uint64_t sh = fast ? tex_hash_sample(mem, total) : fnv_sample(mem, total);
        if (sh == b->sample_hash) return;
    }
    prof_tex_full++; prof_tex_full_bytes += total; if (b->dynamic) prof_tex_dyn++;
    extern void slow_note_full_hash(void), slow_note_upload(uint64_t bytes);  // (slowframe.h)
    slow_note_full_hash();
    uint64_t h = fast ? tex_hash_full(mem, total) : hash_full(mem, total);
    b->full_frame = frame;
    // (the sample is only compared while the texture isn't dynamic, and a dynamic one stays so: none for those)
    if (!fast) b->sample_hash = fnv_sample(mem, total);
    else if (!b->dynamic && !(b->uploaded && h != b->data_hash)) b->sample_hash = tex_hash_sample(mem, total);
    if (b->uploaded && h == b->data_hash && !restyle) return;
    if (b->uploaded && h != b->data_hash) b->dynamic = true;
    // new contents (the game reused the memory for another image, or the data arrived after the first check): which
    // known texture it is, if any, is decided again before this upload patches it
    if (!identified_now && h != b->data_hash) { b->tp = texpatch_marker(t); b->tp_want = b->tp_owner = 0; }
    if (b->tp > 0) b->tp_gen = tp_gen_of(b);
    b->data_hash = h;
    b->uploaded = true;
    if (b->up_state == 3) {  // (an upscaled texture whose memory now holds other contents: back to its own image)
        extern void vk_tex_upscale_drop(NvnTexture *t, TexBackend *b);
        vk_tex_upscale_drop(t, b);
    }
    if (b->format != mf.vf && !b->astc_bw) return;  // unsupported format: nothing sensible to copy
    slow_note_upload(total);
    g_tex_up_cum_bytes += total;
    VkCommandBuffer cb = vk_upload_cmd();
    uint32_t layers = t->layout.layers ? t->layout.layers : 1;
    if (layers > b->layers && b->depth == 1) layers = b->layers;
    uint64_t layer_size = tegra_layer_size(&t->layout);
    bool linear = (t->flags & 0x10) != 0;
    uint32_t levels = t->layout.levels < b->levels ? t->layout.levels : b->levels;
    for (uint32_t layer = 0; layer < layers; layer++) {
        for (uint32_t lv = 0; lv < levels; lv++) {
            LevelLayout l = tegra_level(&t->layout, lv);
            if (b->astc_bw) {  // blocks -> linear block rows -> RGBA8 texels
                const uint8_t *src = (const uint8_t *)swr_las_pointer(t->addr) + layer * layer_size + l.offset;
                uint8_t *blocks = malloc((uint64_t)l.wb * l.hb * 16);
                if (linear) for (uint32_t y = 0; y < l.hb; y++) memcpy(blocks + (uint64_t)y * l.wb * 16, src + (uint64_t)y * t->stride, l.wb * 16);
                else tegra_deswizzle(src, blocks, l.wb, l.hb, 1, 16, l.block_height_log2, l.block_depth_log2);
                if (b->tp > 0 && layer == 0) tp_apply(b, lv, blocks, l.w, l.h, l.wb * 16);
                VkSpan s = vk_transient((uint64_t)l.w * l.h * 4, 16);
                astc_decode_ldr(blocks, l.w, l.h, b->astc_bw, b->astc_bh, b->astc_srgb, s.ptr);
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
            const uint8_t *src = (const uint8_t *)swr_las_pointer(t->addr) + layer * layer_size + l.offset;
            if (linear) {
                for (uint32_t y = 0; y < l.hb; y++) memcpy(lin + (uint64_t)y * row, src + (uint64_t)y * t->stride, row);
            } else {
                tegra_deswizzle(src, lin, l.wb, l.hb, l.d, fi->bpb, l.block_height_log2, l.block_depth_log2);
            }
            if (b->tp > 0 && layer == 0) tp_apply(b, lv, lin, l.w, l.h, row);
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
            if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) continue;  // packed D/S: no CPU layout
            vk_dl_note_upload((void *)b->image, rg.imageExtent.width, rg.imageExtent.height, rg.imageSubresource.mipLevel);
                rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        }
    }
}

// A button prompt the game copied in (exec.c copy_buffer_to_texture), when the controller in use has changed since:
// upload_texture never looks at a copy destination, so the set for the new controller is sent here, at its next use.
static void prompt_restyle(NvnTexture *t, TexBackend *b) {
    LevelLayout l = tegra_level(&t->layout, 0);
    uint32_t row = l.wb * 16;
    VkSpan s = vk_transient((uint64_t)row * l.hb, 16);
    tp_apply(b, 0, (uint8_t *)s.ptr, l.w, l.h, row);
    VkBufferImageCopy rg = {.bufferOffset = s.off, .bufferRowLength = l.wb * 4, .bufferImageHeight = l.hb * 4,
                            .imageSubresource = {b->aspect, 0, 0, 1}, .imageExtent = {l.w, l.h, 1}};
    vk_dl_note_upload((void *)b->image, l.w, l.h, 0);
    rec_CmdCopyBufferToImage(vk_upload_cmd(), s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    b->tp_gen = tp_gen_of(b);
}

// ================================================================== texture upscaling (SwitchRecomp)
// At 4K a character's face covers more screen pixels than its texture has (MUA3 paints a whole character on one or a
// few 1024x1024 BC1 textures, ~150-200 texels for the face), and the ink lines painted in it showed as broken, dotted
// steps. Textures drawn on skinned meshes (characters: exec.c draw_ calls vk_tex_upscale_want) are made 2x larger once,
// on a worker thread, from the game's own data: BC1 / BC2 / BC3 decoded, enlarged with directional cubic interpolation
// (DCCI: each new texel interpolated along the edge, not across it, so thin lines stay whole), their levels built
// down from it, and swapped in at the next use. Shaders see the game's size: the texture reports a scale of 2 (the
// rscale table, as for render targets drawn larger), so sizes, texel fetches and offsets are as before.
// SWR_TEX_UPSCALE: 0 off, 1 always, 2 (default) when the game draws above 1440p. Video memory: at most a quarter of
// the GPU's (none under 3 GB); a texture that would pass it stays as it is.
typedef struct UpJob { TexBackend *b; uint64_t hash; uint8_t *blocks; uint32_t w, h, bpb; int kind; bool srgb;
                       uint8_t *pix; uint32_t ow, oh, levels; uint64_t bytes; int done, orphan; struct UpJob *next;
                       // a texture the GPU filled (the game's buffer -> texture copies): its level 0 read back first
                       VkBuffer rb; VmaAllocation rbm; void *rbp; uint64_t rbseq, rbsize; } UpJob;
static UpJob *up_jobs;
static pthread_mutex_t up_lock = PTHREAD_MUTEX_INITIALIZER;
static int up_running;
static uint64_t up_total, up_cap_bytes = ~0ull, up_count;
static int up_mode(void) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("SWR_TEX_UPSCALE"); m = e ? atoi(e) : 2; }
    return m;
}
static uint64_t up_cap(void) {
    if (up_cap_bytes == ~0ull) {
        const VkPhysicalDeviceMemoryProperties *mp;
        vmaGetMemoryProperties(g_vk.vma, &mp);
        uint64_t best = 0;
        for (uint32_t i = 0; i < mp->memoryHeapCount; i++)
            if ((mp->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp->memoryHeaps[i].size > best) best = mp->memoryHeaps[i].size;
        up_cap_bytes = best < (3ull << 30) ? 0 : best / 4;
        LOG("[tex] texture upscaling: %s, up to %llu MB of video memory\n", up_mode() == 0 ? "off" : up_mode() == 1 ? "on" : "above 1440p",
            (unsigned long long)(up_cap_bytes >> 20));
    }
    return up_cap_bytes;
}
static void bc_color(const uint8_t *s, uint8_t c[4][4], bool bc1) {
    uint16_t c0 = (uint16_t)(s[0] | s[1] << 8), c1 = (uint16_t)(s[2] | s[3] << 8);
    for (int i = 0; i < 2; i++) {
        uint16_t v = i ? c1 : c0;
        uint8_t r = (uint8_t)((v >> 11) * 255 / 31), g = (uint8_t)(((v >> 5) & 63) * 255 / 63), bl = (uint8_t)((v & 31) * 255 / 31);
        c[i][0] = r, c[i][1] = g, c[i][2] = bl, c[i][3] = 255;
    }
    for (int k = 0; k < 3; k++) {
        if (!bc1 || c0 > c1) { c[2][k] = (uint8_t)((2 * c[0][k] + c[1][k]) / 3); c[3][k] = (uint8_t)((c[0][k] + 2 * c[1][k]) / 3); }
        else { c[2][k] = (uint8_t)((c[0][k] + c[1][k]) / 2); c[3][k] = 0; }
    }
    c[2][3] = 255; c[3][3] = (uint8_t)(!bc1 || c0 > c1 ? 255 : 0);
}
// kind 1 BC1, 2 BC2, 3 BC3: w x h texels into RGBA8
static void bc_decode(const uint8_t *src, uint32_t w, uint32_t h, int kind, uint8_t *out) {
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bs = kind == 1 ? 8 : 16;
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t *s = src + ((uint64_t)by * bw + bx) * bs;
            const uint8_t *cs = kind == 1 ? s : s + 8;
            uint8_t c[4][4], a[16];
            bc_color(cs, c, kind == 1);
            if (kind == 2) for (int i = 0; i < 16; i++) a[i] = (uint8_t)(((s[i / 2] >> ((i & 1) * 4)) & 15) * 17);
            else if (kind == 3) {
                uint8_t a0 = s[0], a1 = s[1], pal[8] = {a0, a1};
                if (a0 > a1) for (int i = 1; i < 7; i++) pal[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
                else { for (int i = 1; i < 5; i++) pal[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) / 5); pal[6] = 0; pal[7] = 255; }
                uint64_t bits = 0; for (int i = 0; i < 6; i++) bits |= (uint64_t)s[2 + i] << (8 * i);
                for (int i = 0; i < 16; i++) a[i] = pal[(bits >> (3 * i)) & 7];
            }
            uint32_t idx = (uint32_t)(cs[4] | cs[5] << 8 | cs[6] << 16 | (uint32_t)cs[7] << 24);
            for (int i = 0; i < 16; i++) {
                uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x >= w || y >= h) continue;
                uint8_t *o = out + ((uint64_t)y * w + x) * 4;
                const uint8_t *p = c[(idx >> (2 * i)) & 3];
                o[0] = p[0], o[1] = p[1], o[2] = p[2], o[3] = kind == 1 ? p[3] : a[i];
            }
        }
}
static inline int up_luma(const uint8_t *p) { return p[0] * 2 + p[1] * 5 + p[2] + (p[3] >> 1); }
static inline uint8_t up_clamp(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
// directional cubic interpolation of 4 texels along a line (-1, 9, 9, -1) / 16
static inline void up_cubic(uint8_t *o, const uint8_t *a, const uint8_t *b, const uint8_t *c, const uint8_t *d) {
    for (int k = 0; k < 4; k++) o[k] = up_clamp((-a[k] + 9 * b[k] + 9 * c[k] - d[k] + 8) >> 4);
}
static inline void up_mix(uint8_t *o, const uint8_t *p, const uint8_t *q, int wp, int wq) {
    for (int k = 0; k < 4; k++) o[k] = (uint8_t)((p[k] * wp + q[k] * wq + (wp + wq) / 2) / (wp + wq));
}
// 2x: w x h RGBA8 in -> 2w x 2h out (DCCI: diagonal centres first, then the edge texels from both grids)
static void up_dcci(const uint8_t *in, uint32_t w, uint32_t h, uint8_t *out) {
    uint32_t W = w * 2, H = h * 2;
#define IN(x, y) (in + ((uint64_t)((y) < 0 ? 0 : (y) >= (int)h ? (int)h - 1 : (y)) * w + ((x) < 0 ? 0 : (x) >= (int)w ? (int)w - 1 : (x))) * 4)
#define OUT(x, y) (out + ((uint64_t)((y) < 0 ? 0 : (y) >= (int)H ? (int)H - 1 : (y)) * W + ((x) < 0 ? 0 : (x) >= (int)W ? (int)W - 1 : (x))) * 4)
    for (int y = 0; y < (int)h; y++)
        for (int x = 0; x < (int)w; x++) memcpy(OUT(2 * x, 2 * y), IN(x, y), 4);
    for (int y = 0; y < (int)h; y++)
        for (int x = 0; x < (int)w; x++) {
            int g45 = 0, g135 = 0;  // change along each diagonal over the 4x4 around the centre
            for (int v = -1; v <= 1; v++)
                for (int u = -1; u <= 1; u++) {
                    g45 += abs(up_luma(IN(x + u, y + v + 1)) - up_luma(IN(x + u + 1, y + v)));
                    g135 += abs(up_luma(IN(x + u, y + v)) - up_luma(IN(x + u + 1, y + v + 1)));
                }
            uint8_t *o = OUT(2 * x + 1, 2 * y + 1), p[4], q[4];
            up_cubic(p, IN(x - 1, y - 1), IN(x, y), IN(x + 1, y + 1), IN(x + 2, y + 2));  // along 135 degrees
            up_cubic(q, IN(x - 1, y + 2), IN(x, y + 1), IN(x + 1, y), IN(x + 2, y - 1));  // along 45 degrees
            if (100 * (1 + g45) > 115 * (1 + g135)) memcpy(o, p, 4);
            else if (100 * (1 + g135) > 115 * (1 + g45)) memcpy(o, q, 4);
            else up_mix(o, p, q, 1 + g45, 1 + g135);
        }
    for (int Y = 0; Y < (int)H; Y++)
        for (int X = (Y & 1) ? 0 : 1; X < (int)W; X += 2) {  // the texels with one even and one odd coordinate
            int gh = 0, gv = 0;
            for (int k = -1; k <= 1; k++) {
                gh += abs(up_luma(OUT(X - 1, Y + 2 * k)) - up_luma(OUT(X + 1, Y + 2 * k)));
                gv += abs(up_luma(OUT(X + 2 * k, Y - 1)) - up_luma(OUT(X + 2 * k, Y + 1)));
            }
            uint8_t *o = OUT(X, Y), p[4], q[4];
            up_cubic(p, OUT(X - 3, Y), OUT(X - 1, Y), OUT(X + 1, Y), OUT(X + 3, Y));  // horizontal
            up_cubic(q, OUT(X, Y - 3), OUT(X, Y - 1), OUT(X, Y + 1), OUT(X, Y + 3));  // vertical
            if (100 * (1 + gh) > 115 * (1 + gv)) memcpy(o, q, 4);
            else if (100 * (1 + gv) > 115 * (1 + gh)) memcpy(o, p, 4);
            else up_mix(o, p, q, 1 + gh, 1 + gv);
        }
#undef IN
#undef OUT
}
// ---- block compression of the 2x result (kept as compact as the game's own: BC1, or BC3 where alpha has detail)
static inline uint16_t up_565(const float c[3]) {
    int r = (int)(c[0] * 31 / 255 + 0.5f), g = (int)(c[1] * 63 / 255 + 0.5f), b = (int)(c[2] * 31 / 255 + 0.5f);
    r = r < 0 ? 0 : r > 31 ? 31 : r; g = g < 0 ? 0 : g > 63 ? 63 : g; b = b < 0 ? 0 : b > 31 ? 31 : b;
    return (uint16_t)(r << 11 | g << 5 | b);
}
static inline void up_unpack(uint16_t v, int o[3]) { o[0] = (v >> 11) * 255 / 31; o[1] = ((v >> 5) & 63) * 255 / 63; o[2] = (v & 31) * 255 / 31; }
// one 4x4 colour block: endpoints along the colours' main direction, each texel its nearest of the palette.
// punch: BC1 with texels whose alpha is under half (3 colours + transparent)
static void up_enc_color(const uint8_t px[16][4], bool punch, uint8_t *out) {
    bool tr[16]; int n = 0; float mean[3] = {0};
    for (int i = 0; i < 16; i++) { tr[i] = punch && px[i][3] < 128; if (!tr[i]) { for (int k = 0; k < 3; k++) mean[k] += px[i][k]; n++; } }
    punch = n < 16;  // (3-colour mode only for blocks that have transparent texels)
    uint16_t c0 = 0, c1 = 0;
    if (n) {
        for (int k = 0; k < 3; k++) mean[k] /= n;
        float cv[6] = {0};  // covariance: rr rg rb gg gb bb
        for (int i = 0; i < 16; i++) if (!tr[i]) {
            float d[3] = {px[i][0] - mean[0], px[i][1] - mean[1], px[i][2] - mean[2]};
            cv[0] += d[0] * d[0]; cv[1] += d[0] * d[1]; cv[2] += d[0] * d[2]; cv[3] += d[1] * d[1]; cv[4] += d[1] * d[2]; cv[5] += d[2] * d[2];
        }
        float ax[3] = {1, 1, 1};
        for (int it = 0; it < 6; it++) {  // power iteration
            float v[3] = {cv[0] * ax[0] + cv[1] * ax[1] + cv[2] * ax[2], cv[1] * ax[0] + cv[3] * ax[1] + cv[4] * ax[2],
                          cv[2] * ax[0] + cv[4] * ax[1] + cv[5] * ax[2]};
            float m = fmaxf(fabsf(v[0]), fmaxf(fabsf(v[1]), fabsf(v[2])));
            if (m < 1e-6f) break;
            for (int k = 0; k < 3; k++) ax[k] = v[k] / m;
        }
        float lo = 1e30f, hi = -1e30f;
        for (int i = 0; i < 16; i++) if (!tr[i]) {
            float p = (px[i][0] - mean[0]) * ax[0] + (px[i][1] - mean[1]) * ax[1] + (px[i][2] - mean[2]) * ax[2];
            if (p < lo) lo = p;
            if (p > hi) hi = p;
        }
        float l2 = ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2];
        float e0[3], e1[3];
        for (int k = 0; k < 3; k++) { e0[k] = mean[k] + ax[k] * hi / (l2 > 0 ? l2 : 1); e1[k] = mean[k] + ax[k] * lo / (l2 > 0 ? l2 : 1); }
        c0 = up_565(e0); c1 = up_565(e1);
    }
    // 4-colour mode needs c0 > c1, 3-colour (punch) c0 <= c1
    if (punch ? c0 > c1 : c0 < c1) { uint16_t s = c0; c0 = c1; c1 = s; }
    int pal[4][3], np = 4; up_unpack(c0, pal[0]); up_unpack(c1, pal[1]);
    if (!punch && c0 == c1) np = 1;
    else if (!punch) for (int k = 0; k < 3; k++) { pal[2][k] = (2 * pal[0][k] + pal[1][k]) / 3; pal[3][k] = (pal[0][k] + 2 * pal[1][k]) / 3; }
    else { for (int k = 0; k < 3; k++) pal[2][k] = (pal[0][k] + pal[1][k]) / 2; np = 3; }
    uint32_t idx = 0;
    for (int i = 0; i < 16; i++) {
        int best = 0;
        if (tr[i]) best = 3;
        else {
            int be = 1 << 30;
            for (int p = 0; p < np; p++) {
                int dr = px[i][0] - pal[p][0], dg = px[i][1] - pal[p][1], db = px[i][2] - pal[p][2], e = dr * dr * 2 + dg * dg * 4 + db * db;
                if (e < be) { be = e; best = p; }
            }
        }
        idx |= (uint32_t)best << (2 * i);
    }
    out[0] = (uint8_t)c0; out[1] = (uint8_t)(c0 >> 8); out[2] = (uint8_t)c1; out[3] = (uint8_t)(c1 >> 8);
    out[4] = (uint8_t)idx; out[5] = (uint8_t)(idx >> 8); out[6] = (uint8_t)(idx >> 16); out[7] = (uint8_t)(idx >> 24);
}
static void up_enc_alpha(const uint8_t px[16][4], uint8_t *out) {  // BC3 alpha: 8 values between the extremes
    int a0 = 0, a1 = 255;
    for (int i = 0; i < 16; i++) { if (px[i][3] > a0) a0 = px[i][3]; if (px[i][3] < a1) a1 = px[i][3]; }
    out[0] = (uint8_t)a0; out[1] = (uint8_t)a1;
    int pal[8] = {a0, a1};
    for (int i = 1; i < 7; i++) pal[i + 1] = ((7 - i) * a0 + i * a1) / 7;
    uint64_t bits = 0;
    for (int i = 0; i < 16; i++) {
        int best = 0, be = 1 << 30;
        if (a0 != a1) for (int p = 0; p < 8; p++) { int e = abs(px[i][3] - pal[p]); if (e < be) { be = e; best = p; } }
        bits |= (uint64_t)best << (3 * i);
    }
    for (int i = 0; i < 6; i++) out[2 + i] = (uint8_t)(bits >> (8 * i));
}
// w x h RGBA8 -> BC1 (bc3 false) or BC3 blocks; returns the bytes written
static uint64_t up_encode(const uint8_t *rgba, uint32_t w, uint32_t h, bool bc3, bool punch, uint8_t *out) {
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bs = bc3 ? 16 : 8;
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            uint8_t px[16][4];
            for (int i = 0; i < 16; i++) {
                uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x >= w) x = w - 1;
                if (y >= h) y = h - 1;
                memcpy(px[i], rgba + ((uint64_t)y * w + x) * 4, 4);
            }
            uint8_t *o = out + ((uint64_t)by * bw + bx) * bs;
            if (bc3) { up_enc_alpha(px, o); up_enc_color(px, false, o + 8); }
            else up_enc_color(px, punch, o);
        }
    return (uint64_t)bw * bh * bs;
}

static void *up_worker(void *arg) {
    UpJob *j = arg;
    uint8_t *rgba = malloc((uint64_t)j->w * j->h * 4);
    bc_decode(j->blocks, j->w, j->h, j->kind, rgba);
    free(j->blocks); j->blocks = NULL;
    uint32_t W = j->w * 2, H = j->h * 2, lv = 1;
    for (uint32_t s = W > H ? W : H; s > 1; s >>= 1) lv++;
    uint64_t total = 0;
    for (uint32_t i = 0; i < lv; i++) { uint32_t a = W >> i, c = H >> i; total += (uint64_t)(a ? a : 1) * (c ? c : 1) * 4; }
    uint8_t *pix = malloc(total);
    up_dcci(rgba, j->w, j->h, pix);
    free(rgba);
    uint8_t *prev = pix; uint32_t pw = W, ph = H;
    for (uint32_t i = 1; i < lv; i++) {  // each level a 2x2 average of the one above
        uint32_t nw = pw > 1 ? pw / 2 : 1, nh = ph > 1 ? ph / 2 : 1;
        uint8_t *cur = prev + (uint64_t)pw * ph * 4;
        for (uint32_t y = 0; y < nh; y++)
            for (uint32_t x = 0; x < nw; x++)
                for (int k = 0; k < 4; k++) {
                    uint32_t x0 = x * 2 < pw ? x * 2 : pw - 1, x1 = x * 2 + 1 < pw ? x * 2 + 1 : pw - 1;
                    uint32_t y0 = y * 2 < ph ? y * 2 : ph - 1, y1 = y * 2 + 1 < ph ? y * 2 + 1 : ph - 1;
                    cur[((uint64_t)y * nw + x) * 4 + k] = (uint8_t)((prev[((uint64_t)y0 * pw + x0) * 4 + k] + prev[((uint64_t)y0 * pw + x1) * 4 + k] +
                                                                    prev[((uint64_t)y1 * pw + x0) * 4 + k] + prev[((uint64_t)y1 * pw + x1) * 4 + k] + 2) / 4);
                }
        prev = cur; pw = nw; ph = nh;
    }
    // compressed again: BC1 for the game's BC1 (its transparent texels kept), BC3 for BC2 / BC3
    bool bc3 = j->kind != 1;
    uint64_t enc_total = 0;
    for (uint32_t i = 0; i < lv; i++) {
        uint32_t a = W >> i, c = H >> i; if (!a) a = 1; if (!c) c = 1;
        enc_total += (uint64_t)((a + 3) / 4) * ((c + 3) / 4) * (bc3 ? 16 : 8);
    }
    uint8_t *enc = malloc(enc_total), *src = pix, *dst = enc;
    for (uint32_t i = 0; i < lv; i++) {
        uint32_t a = W >> i, c = H >> i; if (!a) a = 1; if (!c) c = 1;
        dst += up_encode(src, a, c, bc3, true, dst);
        src += (uint64_t)a * c * 4;
    }
    free(pix);
    pthread_mutex_lock(&up_lock);
    j->pix = enc; j->ow = W; j->oh = H; j->levels = lv; j->bytes = enc_total;
    __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
    up_running--;
    pthread_mutex_unlock(&up_lock);
    return NULL;
}
// (exec.c draw_, the render thread) t is sampled by a skinned (character) draw: upscale it if it qualifies
void vk_tex_upscale_want(NvnTexture *t) {
    TexBackend *b = t ? t->backend : NULL;
    if (!b || !b->uploaded || !b->image || __atomic_load_n(&b->up_state, __ATOMIC_ACQUIRE) || !up_mode()) return;  // (not uploaded yet: asked again later)
    if (up_mode() == 2 && g_rs_y < 1.34f) return;  // (auto: only when the game is drawn above 1440p)
    int kind = t->format == 0x41 || t->format == 0x42 || t->format == 0x45 || t->format == 0x46 ? 1
             : t->format == 0x43 || t->format == 0x47 ? 2 : t->format == 0x44 || t->format == 0x48 ? 3 : 0;
    if (!kind || t->target != 1 || (t->flags & 0x18) || b->dynamic || b->tp > 0 || (!b->gpu_owned && !t->addr) || b->up_tries >= 3 ||
        b->format == VK_FORMAT_UNDEFINED || b->width != t->width || b->height != t->height ||
        t->width < 256 || t->height < 256 || t->width > 2048 || t->height > 2048 || b->layers != 1 || b->scalable) {
        static int told;
        if (told++ < 6) LOG("[tex] upscale: %ux%u format %#x kept (target %u flags %#x dynamic %d tp %d gpu %d layers %u)\n", t->width, t->height,
                            t->format, t->target, t->flags, b->dynamic, b->tp, b->gpu_owned, b->layers);
        b->up_state = 4; return;
    }
    uint64_t need = (uint64_t)t->width * t->height * 4 * (kind == 1 ? 1 : 2) / 2 * 4 / 3;  // (2x size, BC1 half a byte a texel, BC3 one)
    pthread_mutex_lock(&up_lock);
    bool room = up_total + need <= up_cap() && up_running < 2;
    if (room) { up_total += need; up_running++; }
    pthread_mutex_unlock(&up_lock);
    if (!room) return;  // (busy: asked again at a later draw; full: stays as it is)
    UpJob *j = calloc(1, sizeof *j);
    j->b = b; j->hash = b->data_hash; j->w = t->width; j->h = t->height; j->kind = kind; j->srgb = t->format >= 0x45;
    j->bpb = kind == 1 ? 8 : 16;
    uint64_t nblk = (uint64_t)((t->width + 3) / 4) * ((t->height + 3) / 4) * j->bpb;
    if (b->gpu_owned) {
        // the pixels are only on the GPU: level 0 copied into a buffer of its own, the work starts once that is done
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = nblk, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &j->rb, &j->rbm, &info) != VK_SUCCESS) {
            free(j);
            pthread_mutex_lock(&up_lock); up_total -= need; up_running--; pthread_mutex_unlock(&up_lock);
            b->up_state = 4; return;
        }
        j->rbp = info.pMappedData; j->rbsize = nblk;
        vk_end_pass();
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {t->width, t->height, 1}};
        rec_CmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, j->rb, 1, &c);
        vk_full_barrier(cb);
        j->rbseq = vk_pending_seq();
    } else {
        const FormatInfo *fi = t->layout.fmt;
        LevelLayout l = tegra_level(&t->layout, 0);
        j->blocks = malloc(nblk > (uint64_t)l.wb * l.hb * fi->bpb ? nblk : (uint64_t)l.wb * l.hb * fi->bpb);
        const uint8_t *src = (const uint8_t *)swr_las_pointer(t->addr) + l.offset;
        if (t->flags & 0x10) for (uint32_t y = 0; y < l.hb; y++) memcpy(j->blocks + (uint64_t)y * l.wb * fi->bpb, src + (uint64_t)y * t->stride, l.wb * fi->bpb);
        else tegra_deswizzle(src, j->blocks, l.wb, l.hb, 1, fi->bpb, l.block_height_log2, l.block_depth_log2);
    }
    b->up_state = 1; b->up_hash = b->data_hash; b->up_bytes = need;
    pthread_mutex_lock(&up_lock);
    j->next = up_jobs; up_jobs = j;
    pthread_mutex_unlock(&up_lock);
    if (!j->rb) { pthread_t th; if (pthread_create(&th, NULL, up_worker, j) == 0) pthread_detach(th); }
}
// (vk_tex, the render thread) a finished upscale of b: its image is replaced by the 2x one
static void up_apply(TexBackend *b) {
    pthread_mutex_lock(&up_lock);
    UpJob **pj = &up_jobs, *j = NULL;
    uint64_t gpu_done = 0; bool have_done = false;
    while (*pj) {
        UpJob *c = *pj;
        if (c->rb) {  // a GPU readback: once it has landed, the blocks go to a worker
            if (!have_done) { gpu_done = vk_completed_seq(); have_done = true; }
            if (gpu_done < c->rbseq) { pj = &c->next; continue; }
            if (c->b) {
                vmaInvalidateAllocation(g_vk.vma, c->rbm, 0, VK_WHOLE_SIZE);
                c->blocks = malloc(c->rbsize);
                memcpy(c->blocks, c->rbp, c->rbsize);
            }
            vmaDestroyBuffer(g_vk.vma, c->rb, c->rbm);
            c->rb = VK_NULL_HANDLE;
            if (!c->b) { *pj = c->next; free(c); up_running--; continue; }
            pthread_t th;
            if (pthread_create(&th, NULL, up_worker, c) == 0) pthread_detach(th);
            pj = &c->next; continue;
        }
        bool done = __atomic_load_n(&c->done, __ATOMIC_ACQUIRE);
        if (done && !c->b) { *pj = c->next; free(c->pix); free(c); continue; }  // (its texture went away)
        if (done && c->b == b && !j) { j = c; *pj = c->next; continue; }
        pj = &c->next;
    }
    pthread_mutex_unlock(&up_lock);
    if (!j) return;
    if (j->hash != b->data_hash) {  // (the game put other contents there meanwhile)
        free(j->pix); free(j);
        pthread_mutex_lock(&up_lock); up_total -= b->up_bytes; pthread_mutex_unlock(&up_lock);
        b->up_state = 0;
        return;
    }
    VkFormat vf = j->kind == 1 ? (j->srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK)
                               : (j->srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK);
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, .imageType = VK_IMAGE_TYPE_2D,
                            .format = vf, .extent = {j->ow, j->oh, 1}, .mipLevels = j->levels, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage img; VmaAllocation mem;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL) != VK_SUCCESS) {
        free(j->pix); free(j); b->up_state = 4;
        pthread_mutex_lock(&up_lock); up_total -= b->up_bytes; pthread_mutex_unlock(&up_lock);
        return;
    }
    views_forget(b);  // (the game's own image is kept: it comes back if the game writes the texture again)
    b->up_oimg = b->image; b->up_omem = b->mem; b->up_ofmt = b->format; b->up_ow = b->width; b->up_oh = b->height;
    b->up_olv = b->levels; b->up_onview = b->nview_fmt;
    b->image = img; b->mem = mem; b->format = vf; b->width = j->ow; b->height = j->oh; b->levels = j->levels; b->nview_fmt = 0;
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkSpan s = vk_transient(j->bytes, 16);
    memcpy(s.ptr, j->pix, j->bytes);
    VkBufferImageCopy rg[16];
    uint64_t off = 0;
    uint32_t n = j->levels < 16 ? j->levels : 16;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t lw = j->ow >> i, lh = j->oh >> i; if (!lw) lw = 1; if (!lh) lh = 1;
        rg[i] = (VkBufferImageCopy){.bufferOffset = s.off + off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1}, .imageExtent = {lw, lh, 1}};
        off += (uint64_t)((lw + 3) / 4) * ((lh + 3) / 4) * (j->kind == 1 ? 8 : 16);
    }
    rec_CmdCopyBufferToImage(cb, s.buf, img, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    free(j->pix); free(j);
    b->up_state = 3;
    up_count++;
    if (up_count <= 3 || up_count % 50 == 0)
        LOG("[tex] upscaled %u textures so far (latest %ux%u), %llu MB of video memory\n", (unsigned)up_count, b->width, b->height,
            (unsigned long long)(up_total >> 20));
}
// a texture's backend going away: an upscale still being made for it is dropped when it finishes
static void up_forget(TexBackend *b) {
    if (!b->up_state) return;
    pthread_mutex_lock(&up_lock);
    for (UpJob *j = up_jobs; j; j = j->next) if (j->b == b) j->b = NULL;
    if (b->up_state == 1 || b->up_state == 3) up_total -= b->up_bytes;
    pthread_mutex_unlock(&up_lock);
    b->up_state = 0;
}

// a shown upscale goes: the game's own image (and its contents) back
static void up_restore(TexBackend *b) {
    if (b->up_state != 3 || !b->up_oimg) return;
    destroy_image(b);  // (the 2x image and its views, once the GPU is done with them)
    b->image = b->up_oimg; b->mem = b->up_omem; b->format = b->up_ofmt; b->width = b->up_ow; b->height = b->up_oh;
    b->levels = b->up_olv; b->nview_fmt = b->up_onview;
    b->up_oimg = VK_NULL_HANDLE; b->up_omem = VK_NULL_HANDLE;
}
void vk_tex_upscale_forget(TexBackend *b) { up_restore(b); up_forget(b); }
void vk_tex_upscale_drop(NvnTexture *t, TexBackend *b);
// (exec.c) t is the source of a copy: the copy reads the game's own image
void vk_tex_upscale_off(NvnTexture *t) { TexBackend *b = t ? t->backend : NULL; if (b) vk_tex_upscale_drop(t, b); }
// the game writes the texture (an upload, a copy, drawing into it): its own image again; made again at a later
// draw from the new contents, at most 3 times
void vk_tex_upscale_drop(NvnTexture *t, TexBackend *b) {
    (void)t;
    if (b->up_state != 1 && b->up_state != 3) return;
    up_restore(b);
    up_forget(b);
    b->up_tries++;
}

TexBackend *vk_tex(NvnTexture *t, bool for_render) {
    TexBackend *b = tex_backend(t);
    if (b->pending_rgba) upload_pending(b);
    if (for_render) vk_tex_upscale_drop(t, b);  // (the game draws or copies into it: its own image again)
    if (b->up_state == 1) up_apply(b);
    if (!for_render && b->gpu_owned && b->tp > 0 && b->tp <= TEXPATCH_RECOLOUR_BASE && b->image && b->tp_gen != tp_gen_of(b)) prompt_restyle(t, b);
    if (for_render) b->gpu_owned = true;
    else if (!b->gpu_owned) {
        extern uint64_t prof_up_ns;
        uint64_t t0 = SDL_GetTicksNS();
        upload_texture(t, b);
        uint64_t d = SDL_GetTicksNS() - t0;
        g_tex_up_cum_ns += d;
        if (prof_up_ns != ~0ull) prof_up_ns += d;
    }
    return b;
}

// A GPU write (render target, copy destination): the contents are at the current render scale from here on.
void renderer_mark_gpu_owned(NvnTexture *t) {
    TexBackend *b = tex_backend(t);
    if (b->up_state == 1 || b->up_state == 3) vk_tex_upscale_drop(t, b);  // (new contents: the game's own image)
    b->gpu_owned = true;
    if (b->scalable) { b->sx = g_rs_x; b->sy = g_rs_y; }
}
bool renderer_is_gpu_owned(NvnTexture *t) { return tex_backend(t)->gpu_owned; }
void backend_pool_written(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

// Host-produced texel data (decoded video, any thread): applied on the render thread at the texture's next use.
static void upload_rgba_now(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride) {
    TexBackend *b = t->backend;
    if (!b) return;  // the game binds the texture before decoding into it; first frames may arrive earlier
    void *copy = malloc((size_t)stride * h);
    memcpy(copy, rgba, (size_t)stride * h);
    pthread_mutex_lock(&pending_lock);
    free(b->pending_rgba);
    b->pending_rgba = copy;
    b->pending_w = w; b->pending_h = h; b->pending_stride = stride;
    b->pending_nv12 = false;
    b->gpu_owned = true;
    pthread_mutex_unlock(&pending_lock);
}

// Decoded video as NV12 (runtime/hle/movie.c): the planes (half the bytes of RGBA) go to the GPU, which converts them
// into the texture (exec.c vk_convert_nv12) - swscale plus the RGBA upload cost mid-range CPUs most of a frame at the
// movies' 60 fps. false: a texture format this doesn't handle (the caller converts on the CPU).
static bool nv12_format_ok(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB;
}
static bool upload_nv12_now(NvnTexture *t, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off);
// Movie frames (runtime/hle/movie.c, the game thread): with the render thread on they are queued behind the lists
// already submitted (rqueue.c), as a copy.
void renderer_upload_rgba(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride) {
    if (!rq_on()) { upload_rgba_now(t, rgba, w, h, stride); return; }
    if (!t->backend) return;
    size_t n = (size_t)stride * h;
    void *copy = malloc(n);
    memcpy(copy, rgba, n);
    rq_upload(t, RQ_UPLOAD_RGBA, copy, w, h, stride, 0);
}
bool renderer_upload_nv12(NvnTexture *t, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    if (!rq_on()) return upload_nv12_now(t, nv12, w, h, stride, uv_off);
    if (!t->backend) return true;
    if (!nv12_format_ok(vk_format(t->format))) return false;
    size_t n = (size_t)uv_off + (size_t)stride * (h / 2);
    void *copy = malloc(n);
    memcpy(copy, nv12, n);
    rq_upload(t, RQ_UPLOAD_NV12, copy, w, h, stride, uv_off);
    return true;
}
void backend_upload_now(NvnTexture *t, int kind, void *data, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    if (kind == RQ_UPLOAD_RGBA) upload_rgba_now(t, data, w, h, stride);
    else upload_nv12_now(t, data, w, h, stride, uv_off);
    free(data);
}
static bool upload_nv12_now(NvnTexture *t, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    TexBackend *b = t->backend;
    if (!b) return true;  // (as renderer_upload_rgba: a frame before the texture is first bound is dropped)
    if (!nv12_format_ok(b->format)) return false;
    size_t n = (size_t)uv_off + (size_t)stride * (h / 2);
    void *copy = malloc(n);
    memcpy(copy, nv12, n);
    pthread_mutex_lock(&pending_lock);
    free(b->pending_rgba);
    b->pending_rgba = copy;
    b->pending_w = w; b->pending_h = h; b->pending_stride = stride;
    b->pending_nv12 = true;
    b->pending_uv_off = uv_off;
    b->gpu_owned = true;
    pthread_mutex_unlock(&pending_lock);
    return true;
}

// ================================================================== views
#define VIEW_TAB 16384
typedef struct { TexBackend *b; uint64_t k1, k2; VkImageView view; } ViewEnt;
static ViewEnt view_tab[VIEW_TAB];

// Views may still be referenced by submitted or pending work: destroyed once that has completed.
void vk_views_forget(TexBackend *b) { views_forget(b); }
uint32_t vk_view_gen;  // bumped whenever a cached view may be destroyed (exec.c's per-frame texture memo)
static void views_forget(TexBackend *b) {
    vk_view_gen++;
    for (int i = 0; i < VIEW_TAB; i++)
        if (view_tab[i].b == b) { defer((Dead){.view = view_tab[i].view}); view_tab[i].b = NULL; view_tab[i].view = VK_NULL_HANDLE; }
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

// Format views of a VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT image must stay in the image format's compatibility class:
// ordinary colour formats of the same texel size, a compressed format only with its own class (BCn / ASTC block size:
// unorm, snorm and sRGB twins). Anything else is invalid usage (the Metal side aborted on it: a texture pool slot whose
// texture was finalized and the address reused by another format, runtime/nvn/objects.c).
static int vk_color_bytes(VkFormat f) {  // texel size of an ordinary colour format, 0 = not one
    switch (f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_SRGB:
        return 1;
    case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8_SRGB: case VK_FORMAT_R4G4B4A4_UNORM_PACK16: case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
    case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16: case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
    case VK_FORMAT_B5G5R5A1_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
        return 2;
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        return 4;
    case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return 8;
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_SFLOAT:
        return 16;
    default:
        return 0;
    }
}
static int vk_block_class(VkFormat f) {  // compressed formats: one id per compatibility class, 0 = not compressed
    if (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK) return 1 + (f - VK_FORMAT_BC1_RGB_UNORM_BLOCK) / 2;
    if (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) return 100 + (f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) / 2;
    return 0;
}
static bool vk_view_compatible(VkFormat image, VkFormat view) {
    if (image == view) return true;
    int ib = vk_color_bytes(image), vb = vk_color_bytes(view);
    if (ib || vb) return ib == vb;
    int ic = vk_block_class(image);
    return ic && ic == vk_block_class(view);
}

// render: attachment view (one level, one layer). Otherwise a sampled view of type want_textype (TEXTYPE_*),
// with the NVN component swizzle, converting between compatible types the way renderer.m does.
VkImageView vk_view(NvnTexture *t, const NvnTextureView *v, bool has_view, bool render, int want_textype) {
    TexBackend *b = vk_tex(t, render);
    if (!has_view) v = NULL;
    // (an upscaled texture: the format the game's own image has, vk_view_format gives its RGBA8 match)
    VkFormat fmt = b->up_state == 3 ? b->up_ofmt : b->format;
    if (v && (v->setmask & 4) && !(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
        VkFormat vf = fmt_of(v->format).vf;
        if (vk_format(t->format) == fmt && vf != fmt) {  // (fallback images keep their own format)
            if (vk_view_compatible(fmt, vf)) fmt = vf;
            else {
                static int nlog;
                if (!nlog++)
                    LOG("[vk] texture %ux%u fmt %#x (vk %d) can't be viewed as nvn %#x (vk %d): its own format instead "
                        "(logged once)\n", t->width, t->height, t->format, b->format, v->format, vf);
            }
        }
    }
    uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0;
    uint32_t nlv = v && (v->setmask & 1) && v->num_levels ? v->num_levels : b->levels - (lv0 < b->levels ? lv0 : 0);
    uint32_t ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
    uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : b->layers - (ly0 < b->layers ? ly0 : 0);
    if (lv0 >= b->levels) lv0 = b->levels - 1;
    if (lv0 + nlv > b->levels) nlv = b->levels - lv0;
    if (ly0 >= b->layers) ly0 = b->layers - 1;
    if (ly0 + nly > b->layers) nly = b->layers - ly0;
    if (render) {
        VkImageViewType type = b->base_type == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        if (b->base_type == VK_IMAGE_VIEW_TYPE_3D) return VK_NULL_HANDLE;  // (3D render targets: not used by the game)
        return vk_image_view(b, type, fmt, lv0, 1, ly0, 1, IDENTITY, b->aspect);
    }
    VkImageAspectFlags aspect = b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect;
    VkComponentMapping sw = IDENTITY;
    if (!(b->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) && b->samples == 1) {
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
    }
    VkImageViewType want = view_type_for(want_textype);
    VkImageViewType have = b->base_type;
    if (b->samples > 1) return vk_dummy_view(want_textype);  // multisampled images can't be sampled as 2D
    if (want == have) {
        if (have == VK_IMAGE_VIEW_TYPE_CUBE) nly = 6;
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, nly, sw, aspect);
    }
    if (want == VK_IMAGE_VIEW_TYPE_2D && (have == VK_IMAGE_VIEW_TYPE_2D_ARRAY || have == VK_IMAGE_VIEW_TYPE_CUBE))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, 1, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_2D_ARRAY && (have == VK_IMAGE_VIEW_TYPE_2D || have == VK_IMAGE_VIEW_TYPE_CUBE))
        return vk_image_view(b, want, fmt, lv0, nlv, ly0, have == VK_IMAGE_VIEW_TYPE_CUBE ? nly : 1, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_CUBE && have == VK_IMAGE_VIEW_TYPE_2D_ARRAY && b->layers >= 6 && b->width == b->height)
        return vk_image_view(b, want, fmt, lv0, nlv, ly0 + 6 <= b->layers ? ly0 : 0, 6, sw, aspect);
    if (want == VK_IMAGE_VIEW_TYPE_1D_ARRAY && have == VK_IMAGE_VIEW_TYPE_1D)
        return vk_image_view(b, want, fmt, lv0, nlv, 0, 1, sw, aspect);
    static int nlog;
    if (nlog++ < 30) LOG("[tex] type mismatch: want %d have %d (%ux%ux%u target %u fmt %#x layers %u)\n", want, have, t->width,
                         t->height, t->depth, t->target, t->format, b->layers);
    return vk_dummy_view(want_textype);
}

// SwitchRecomp: a view for imageStore. The shader owns the contents from here on (no uploads from guest memory).
VkImageView vk_storage_view(NvnTexture *t, int textype) {
    TexBackend *b = vk_tex(t, false);
    b->gpu_owned = true;
    return vk_image_view(b, view_type_for(textype), b->format, 0, 1, 0, b->layers, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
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
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                            .imageType = vt == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D
                                       : vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1, 1, 1}, .mipLevels = 1, .arrayLayers = cube ? 6 : 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL));
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_COLOR_BIT);
    VkClearColorValue zero = {{0, 0, 0, 0}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, cube ? 6 : 1};
    if (!getenv("SWR_LAS_CLEAR_1D") && (vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY)) {
        // (a clear of a 1D image lost the device on a GTX 1070: fill it with a copy instead)
        static const uint32_t black = 0;
        VkSpan sp_ = vk_transient_copy(&black, 4, 16);
        VkBufferImageCopy rg_ = {.bufferOffset = sp_.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {1, 1, 1}};
        rec_CmdCopyBufferToImage(cb, sp_.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg_);
    } else rec_CmdClearColorImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
    b->format = VK_FORMAT_R8G8B8A8_UNORM;
    b->levels = 1;
    b->layers = cube ? 6 : 1;
    views[textype] = vk_image_view(b, vt, b->format, 0, 1, 0, cube ? 6 : 1, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
    return views[textype];
}

// Depth compare (sampler*Shadow) needs a view whose format has SAMPLED_IMAGE_DEPTH_COMPARISON: the RGBA8 dummy above
// has not (VUID-vkCmdDrawIndexed-None-06479). Shadow slots with nothing usable bound get a 1x1 depth image instead,
// cleared to 1.0: the farthest depth, so a less / less-equal compare reads it as lit (no shadow), as an empty shadow
// map would. D32_SFLOAT where it can be compared, else D16_UNORM. 3D (no shadow form) and 1D (depth 1D images are not
// required) types keep the colour dummy.
bool vk_format_depth_compare(VkFormat f) {
    static VkFormat fs[16];
    static int8_t ok[16];
    static int n;
    for (int i = 0; i < n; i++) if (fs[i] == f) return ok[i];
    VkFormatProperties3 p3 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &p3};
    vkGetPhysicalDeviceFormatProperties2(g_vk.phys, f, &p2);
    bool r = (p3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT) != 0;
    if (n < 16) { fs[n] = f; ok[n++] = r; }
    return r;
}

// t's sampled image can be read with a depth compare (a depth image of a comparable format)
bool vk_tex_depth_compare(NvnTexture *t) {
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    return b && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && vk_format_depth_compare(b->format);
}

VkImageView vk_dummy_depth_view(int textype) {
    static TexBackend dummies[10];
    static VkImageView views[10];
    if (textype < 0 || textype >= 10) textype = TEXTYPE_2D;
    if (views[textype]) return views[textype];
    VkImageViewType vt = view_type_for(textype);
    if (vt != VK_IMAGE_VIEW_TYPE_2D && vt != VK_IMAGE_VIEW_TYPE_2D_ARRAY && vt != VK_IMAGE_VIEW_TYPE_CUBE &&
        vt != VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
        return vk_dummy_view(textype);
    static VkFormat df;
    if (!df) {
        df = vk_format_depth_compare(VK_FORMAT_D32_SFLOAT) ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_D16_UNORM;
        LOG("[vk] shadow slot dummy: 1x1 %s cleared to 1.0\n", df == VK_FORMAT_D32_SFLOAT ? "D32_SFLOAT" : "D16_UNORM");
    }
    bool cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    uint32_t layers = cube ? 6 : 1;
    TexBackend *b = &dummies[textype];
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                            .imageType = VK_IMAGE_TYPE_2D, .format = df, .extent = {1, 1, 1}, .mipLevels = 1,
                            .arrayLayers = layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL) != VK_SUCCESS) {
        LOG("[vk] shadow slot dummy: depth image creation failed, the colour dummy instead\n");
        return views[textype] = vk_dummy_view(textype);
    }
    VkCommandBuffer cb = vk_upload_cmd();
    vk_image_init_layout(cb, b->image, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkClearDepthStencilValue one = {1.0f, 0};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, layers};
    rec_CmdClearDepthStencilImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &all);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    rec_CmdPipelineBarrier2(cb, &di);
    b->format = df;
    b->levels = 1;
    b->layers = layers;
    b->aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    views[textype] = vk_image_view(b, vt, df, 0, 1, 0, layers, IDENTITY, VK_IMAGE_ASPECT_DEPTH_BIT);
    if (!views[textype]) views[textype] = vk_dummy_view(textype);
    return views[textype];
}

// Throwaway color attachment for passes that have none (exec.c begin_pass, Intel only): R8, at least w x h (the pass's
// render area: the attachments' level extent, which Dynamic resolution's sub-rect lies inside), never sampled; its
// contents are don't-care. One image per sample count, grown to the largest render area seen (the outgrown one is
// destroyed once the submissions that may use it are done), so changing render scales don't pile up images. Only the
// image is kept: its view comes from the view table on each use, like a game target's (a cached handle could be
// evicted from that table and destroyed under us). Called by the translating thread only (the render thread, or the
// game's GPU thread with LARECOMP_RENDER_THREAD=0), as vk_dummy_view and the view table are.
VkImageView vk_dummy_color_view(uint32_t w, uint32_t h, uint32_t samples) {
    static TexBackend imgs[5];  // samples 1, 2, 4, 8, 16
    int k = 0;
    while (k < 4 && (1u << k) < samples) k++;
    TexBackend *b = &imgs[k];
    if (!b->image || b->width < w || b->height < h || b->samples != samples) {
        if (b->width > w) w = b->width;
        if (b->height > h) h = b->height;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_R8_UNORM, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkImage img;
        VmaAllocation mem;
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL) != VK_SUCCESS) return VK_NULL_HANDLE;
        if (b->image) { views_forget(b); defer((Dead){.img = b->image, .mem = b->mem}); }
        vk_image_init_layout(vk_upload_cmd(), img, VK_IMAGE_ASPECT_COLOR_BIT);
        *b = (TexBackend){.image = img, .mem = mem, .format = VK_FORMAT_R8_UNORM, .base_type = VK_IMAGE_VIEW_TYPE_2D,
                          .width = w, .height = h, .depth = 1, .layers = 1, .levels = 1, .samples = samples,
                          .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .gpu_owned = true};
        LOG("[vk] placeholder color attachment %ux%u (samples %u) for passes without one\n", w, h, samples);
    }
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, 0, 1, 0, 1, IDENTITY, VK_IMAGE_ASPECT_COLOR_BIT);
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

int g_opt_tex_aniso;   // (main.c texture_filtering)
// SwitchRecomp PC Settings: texture filtering / texture quality / shadow quality apply live. A descriptor's backend is
// a SampRef of the settings generation it was made in; vk_samplers_changed() starts a new generation, so every
// descriptor makes its sampler again with the new settings. VkSamplers are shared by their create info and never
// destroyed (sets made earlier may still name them); flipping back to earlier settings reuses the earlier ones.
typedef struct { VkSampler s; uint32_t gen; } SampRef;
typedef struct {
    uint32_t mag, min, mip, au, av, aw, aniso_on, cmp_on, cmp_op, border;
    float min_lod, max_lod, bias, max_aniso, cb[4];
} SampKey;
static volatile uint32_t g_sampler_gen = 1;
static SampKey *s_keys;
static VkSampler *s_samps;
static SampRef **s_refs;
static int s_n, s_cap;
static volatile int s_lock;
void vk_samplers_changed(void) { __atomic_add_fetch(&g_sampler_gen, 1, __ATOMIC_RELEASE); }
// SwitchRecomp texture upscaling: character textures (upscaled: up_state 3) are sampled with blending between mip
// levels and 16x anisotropic filtering, whatever the game's sampler asks. A face drawn smaller than its texture (the
// pause screen at 4K) with one mip level picked, or none, skipped texels of its 1-texel ink lines: dotted lines.
VkSampler vk_sampler(NvnSamplerDesc *d);
VkSampler vk_sampler_smooth(NvnSamplerDesc *d) {
    if (d->compare_mode) return vk_sampler(d);
    static struct { NvnSamplerDesc key, copy; bool used; } tab[64];
    static int told;
    if (told++ < 3)
        LOG("[tex] character sampler: game asks min filter %u mag %u, lod %.2f..%.3g bias %.2f aniso %.1f; drawn smooth\n", d->min_filter,
            d->mag_filter, d->lod_min, d->lod_max, d->lod_bias, d->max_aniso);
    NvnSamplerDesc k = *d; k.backend = NULL;
    uint32_t hsh = 2166136261u;
    for (size_t i = 0; i < sizeof k; i++) hsh = (hsh ^ ((const uint8_t *)&k)[i]) * 16777619u;
    for (int n = 0; n < 64; n++) {
        int s = (int)((hsh + n) & 63);
        if (tab[s].used && !memcmp(&tab[s].key, &k, sizeof k)) return vk_sampler(&tab[s].copy);
        if (!tab[s].used) {
            tab[s].used = true; tab[s].key = k; tab[s].copy = k;
            NvnSamplerDesc *c = &tab[s].copy;
            c->min_filter = 5;  // linear, mip levels blended
            c->mag_filter = 1;
            if (d->min_filter <= 1) c->lod_max = 1001;  // (no mips asked: all of them)
            // MUA3's character samplers ask a LOD bias of -1 (a level sharper than the screen size): shrunk, a 1-texel
            // ink line had every other texel skipped. The 2x texture keeps the detail a negative bias was after.
            if (c->lod_bias < 0) c->lod_bias = 0;
            if (g_vk.aniso_ok) c->max_aniso = 16;
            return vk_sampler(c);
        }
    }
    return vk_sampler(d);  // (table full)
}

VkSampler vk_sampler(NvnSamplerDesc *d) {
    uint32_t gen = __atomic_load_n(&g_sampler_gen, __ATOMIC_ACQUIRE);
    SampRef *ref = (SampRef *)d->backend;
    if (ref && ref->gen == gen) return ref->s;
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
    si.mipLodBias = d->lod_bias;
    extern float g_opt_texture_mip_bias;
    if (mf > 1 && !d->compare_mode && g_opt_texture_mip_bias > 0) {
        float limit = g_vk.props.limits.maxSamplerLodBias;
        si.mipLodBias = fminf(limit, fmaxf(-limit, si.mipLodBias + g_opt_texture_mip_bias));
    }
    if (d->max_aniso > 1) { si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = fminf(d->max_aniso, 16); }
    {   // SwitchRecomp: PC Settings "Texture filtering" (texture_filtering=4/8/16, main.c): at least that much on mipmapped,
        // non-shadow samplers. Samplers are made once, so it applies from the next start.
        extern int g_opt_tex_aniso;
        if (g_opt_tex_aniso > 1 && mf > 1 && !d->compare_mode && g_vk.aniso_ok) {
            si.anisotropyEnable = VK_TRUE;
            si.maxAnisotropy = fminf(fmaxf(si.maxAnisotropy, (float)g_opt_tex_aniso), 16);
        }
    }
    static float lodmin = -1;
    if (lodmin < 0) lodmin = getenv("LARECOMP_LOD_MIN") ? (float)atof(getenv("LARECOMP_LOD_MIN")) : 0;
    if (lodmin > 0 && mf > 1) si.minLod = fmaxf(si.minLod, lodmin);
    static int stest = -1;
    if (stest < 0) stest = getenv("LARECOMP_SAMPLER_TEST") != NULL;
    if (stest && mf > 1) { si.minLod = 0; si.maxLod = VK_LOD_CLAMP_NONE; si.anisotropyEnable = VK_TRUE; si.maxAnisotropy = 16; }
    if (d->compare_mode) {
        si.compareEnable = VK_TRUE;
        si.compareOp = getenv("LARECOMP_NO_SHADOW") ? VK_COMPARE_OP_ALWAYS : compare_op(d->compare_func);
        extern int g_opt_shadow_nearest;
        if (g_opt_shadow_nearest) {
            si.magFilter = VK_FILTER_NEAREST;
            si.minFilter = VK_FILTER_NEAREST;
            si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            si.anisotropyEnable = VK_FALSE;
        }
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
    SampKey k;
    memset(&k, 0, sizeof k);
    k.mag = si.magFilter; k.min = si.minFilter; k.mip = si.mipmapMode;
    k.au = si.addressModeU; k.av = si.addressModeV; k.aw = si.addressModeW;
    k.aniso_on = si.anisotropyEnable; k.cmp_on = si.compareEnable; k.cmp_op = si.compareOp; k.border = si.borderColor;
    k.min_lod = si.minLod; k.max_lod = si.maxLod; k.bias = si.mipLodBias; k.max_aniso = si.anisotropyEnable ? si.maxAnisotropy : 0;
    if (si.pNext) memcpy(k.cb, cb.customBorderColor.float32, 16);
    while (__atomic_exchange_n(&s_lock, 1, __ATOMIC_ACQUIRE)) {}
    int i = 0;
    for (; i < s_n; i++) if (!memcmp(&s_keys[i], &k, sizeof k)) break;
    if (i == s_n) {
        if (s_n == s_cap) {
            int nc = s_cap ? s_cap * 2 : 256;
            SampKey *nk = realloc(s_keys, nc * sizeof *nk);
            if (nk) s_keys = nk;
            VkSampler *ns = realloc(s_samps, nc * sizeof *ns);
            if (ns) s_samps = ns;
            SampRef **nr = realloc(s_refs, nc * sizeof *nr);
            if (nr) s_refs = nr;
            if (!nk || !ns || !nr) {   // (out of memory: an uncached sampler, as before)
                __atomic_store_n(&s_lock, 0, __ATOMIC_RELEASE);
                VkSampler s;
                VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s));
                return s;
            }
            s_cap = nc;
        }
        VK_CHECK(vkCreateSampler(g_vk.dev, &si, NULL, &s_samps[i]));
        s_keys[i] = k; s_refs[i] = NULL; s_n++;
    }
    SampRef *r = s_refs[i];
    if (!r || r->gen != gen) {   // (the old generation's ref stays allocated: descriptors may still point at it)
        SampRef *nr = malloc(sizeof *nr);
        if (nr) { nr->s = s_samps[i]; nr->gen = gen; s_refs[i] = r = nr; }
    }
    VkSampler s = s_samps[i];
    if (r && r->gen == gen) d->backend = r;
    __atomic_store_n(&s_lock, 0, __ATOMIC_RELEASE);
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

void backend_texture_view_format(NvnTexture *t, uint32_t format) { (void)t; (void)format; }  // (images are made mutable-format)

// (MUA3 per-player button prompts, cmdbuf.c) the prompt marker of a texture: texpatch id, or -1 (not a prompt / not
// seen yet); and a player HUD's claim on it. A texture two players' HUDs both draw stays with the controller in use
// (0xFF), so a shared picture never flips between sets. Read by the render thread, written by the game's: a byte.
int vk_tex_prompt_id(NvnTexture *t) {
    TexBackend *b = t ? t->backend : NULL;
    return b && b->tp > 0 && b->tp <= TEXPATCH_RECOLOUR_BASE ? b->tp - 1 : -1;
}
// A button prompt in one set, for one player's HUD: the HUDs share the game's texture, so each set gets a private copy
// (a host-only NvnTexture with the same layout). It is never filled from guest memory (gpu_owned): prompt_restyle
// writes the set's level 0 from the prompt files, on its first use (tp_gen starts out of range) and whenever its
// set changes. Keyed by the game's texture, its address, size, format and marker; at most 64 pictures.
NvnTexture *vk_prompt_variant(NvnTexture *t, int set) {
    TexBackend *ob = t ? t->backend : NULL;
    if (!ob || ob->tp <= 0 || ob->tp > TEXPATCH_RECOLOUR_BASE || set < 0 || set > 2 || !ob->image) {
        static int said; if (said < 6) { said++; LOG("icons: no copy for %p (backend %p tp %d image %d set %d)\n", (void *)t, (void *)ob, ob ? ob->tp : 0, ob && ob->image ? 1 : 0, set); }
        return t;
    }
    static struct { NvnTexture *src; uint64_t addr; uint32_t w, h, fmt; int tp; NvnTexture *v[3]; } m[64];
    static int n;
    int i = 0;
    for (; i < n; i++)
        if (m[i].src == t && m[i].addr == t->addr && m[i].w == t->width && m[i].h == t->height && m[i].fmt == t->format && m[i].tp == ob->tp) break;
    if (i == n) {
        if (n == 64) return t;
        memset(&m[n], 0, sizeof m[n]);
        m[n].src = t; m[n].addr = t->addr; m[n].w = t->width; m[n].h = t->height; m[n].fmt = t->format; m[n].tp = ob->tp;
        n++;
    }
    if (!m[i].v[set]) {
        NvnTexture *c = malloc(sizeof *c);
        if (!c) return t;
        *c = *t;
        c->backend = NULL;
        c->pool_refs = 0;
        TexBackend *b = tex_backend(c);
        b->gpu_owned = true;
        b->uploaded = true;
        b->tp = ob->tp;
        b->tp_want = (uint8_t)(set + 1);
        b->tp_owner = 9;
        b->tp_gen = 0xFFFFFFFFu;
        m[i].v[set] = c;
        LOG("icons: copy of prompt %d (%ux%u, %u levels) for set %d: %p\n", ob->tp - 1, t->width, t->height, t->levels, set, (void *)c);
    }
    return m[i].v[set];
}
void vk_tex_claim_set(NvnTexture *t, int owner, int set) {
    TexBackend *b = t ? t->backend : NULL;
    if (!b || set > 2 || b->tp_want == 0xFF) return;
    if (set < 0) { if (b->tp_owner == (uint8_t)owner && b->tp_want) b->tp_want = 0; return; }  // (that player has no controller now)
    // owner (the HUD, 1..4) is kept beside the set: one HUD may change its set (that player switched controller)
    uint8_t want = (uint8_t)(set + 1);
    if (!b->tp_owner) b->tp_owner = (uint8_t)owner;
    if (b->tp_owner != (uint8_t)owner) { b->tp_want = 0xFF; return; }
    if (b->tp_want != want) b->tp_want = want;
}
