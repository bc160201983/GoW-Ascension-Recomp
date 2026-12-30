/*
 * ps3recomp - Windows live renderer on Vulkan: DirectX formats as Vulkan formats.
 *
 * C only (array designators). It uses the names of the Windows header, so it must
 * come before rsx_texture_formats.h and rsx_vertex_formats.h, which define some
 * of the same names as macros.
 */
#ifndef PS3RECOMP_RSX_VK_FORMAT_H
#define PS3RECOMP_RSX_VK_FORMAT_H

#include "rsx_vk_device.h"

#include <dxgiformat.h>

typedef struct rsx_vk_format {
    VkFormat           format;
    VkImageAspectFlags aspects;            /* of an image or view with this format */
    uint32_t           block_w, block_h;   /* pixels in a block: 1x1, or 4x4 for BC */
    uint32_t           block_bytes;        /* of a block in a buffer. Stencil: see _copy_bytes */
    VkComponentMapping swizzle;            /* channel order for sampling, 0 = unchanged */
} rsx_vk_format;

#define RSX_VK_COLOR_(dx, vk, bytes) \
    [DXGI_FORMAT_##dx] = { VK_FORMAT_##vk, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, bytes, {0} }
#define RSX_VK_BC_(dx, vk, bytes) \
    [DXGI_FORMAT_##dx] = { VK_FORMAT_##vk, VK_IMAGE_ASPECT_COLOR_BIT, 4, 4, bytes, {0} }
#define RSX_VK_DEPTH_(dx, vk, aspects, bytes) \
    [DXGI_FORMAT_##dx] = { VK_FORMAT_##vk, aspects, 1, 1, bytes, {0} }
#define RSX_VK_D_  VK_IMAGE_ASPECT_DEPTH_BIT
#define RSX_VK_DS_ (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)

/* DirectX names packed formats from the lowest bit, Vulkan (_PACK) from the
 * highest: B5G6R5 and R5G6B5_PACK16 are the same bits. */
static const rsx_vk_format rsx_vk_format_table[] = {
    RSX_VK_COLOR_(R32G32B32A32_FLOAT,  R32G32B32A32_SFLOAT, 16),
    RSX_VK_COLOR_(R32G32B32A32_UINT,   R32G32B32A32_UINT, 16),
    RSX_VK_COLOR_(R32G32B32_FLOAT,     R32G32B32_SFLOAT, 12),
    RSX_VK_COLOR_(R32G32B32_UINT,      R32G32B32_UINT, 12),
    RSX_VK_COLOR_(R16G16B16A16_FLOAT,  R16G16B16A16_SFLOAT, 8),
    RSX_VK_COLOR_(R16G16B16A16_UNORM,  R16G16B16A16_UNORM, 8),
    RSX_VK_COLOR_(R16G16B16A16_SNORM,  R16G16B16A16_SNORM, 8),
    RSX_VK_COLOR_(R16G16B16A16_UINT,   R16G16B16A16_UINT, 8),
    RSX_VK_COLOR_(R16G16B16A16_SINT,   R16G16B16A16_SINT, 8),
    RSX_VK_COLOR_(R32G32_FLOAT,        R32G32_SFLOAT, 8),
    RSX_VK_COLOR_(R32G32_UINT,         R32G32_UINT, 8),
    RSX_VK_COLOR_(R10G10B10A2_UNORM,   A2B10G10R10_UNORM_PACK32, 4),
    RSX_VK_COLOR_(R11G11B10_FLOAT,     B10G11R11_UFLOAT_PACK32, 4),
    RSX_VK_COLOR_(R8G8B8A8_UNORM,      R8G8B8A8_UNORM, 4),
    RSX_VK_COLOR_(R8G8B8A8_UNORM_SRGB, R8G8B8A8_SRGB, 4),
    RSX_VK_COLOR_(R8G8B8A8_SNORM,      R8G8B8A8_SNORM, 4),
    RSX_VK_COLOR_(R8G8B8A8_UINT,       R8G8B8A8_UINT, 4),
    RSX_VK_COLOR_(B8G8R8A8_UNORM,      B8G8R8A8_UNORM, 4),
    RSX_VK_COLOR_(B8G8R8A8_UNORM_SRGB, B8G8R8A8_SRGB, 4),
    RSX_VK_COLOR_(R16G16_FLOAT,        R16G16_SFLOAT, 4),
    RSX_VK_COLOR_(R16G16_UNORM,        R16G16_UNORM, 4),
    RSX_VK_COLOR_(R16G16_SNORM,        R16G16_SNORM, 4),
    RSX_VK_COLOR_(R16G16_UINT,         R16G16_UINT, 4),
    RSX_VK_COLOR_(R16G16_SINT,         R16G16_SINT, 4),
    RSX_VK_COLOR_(R32_FLOAT,           R32_SFLOAT, 4),
    RSX_VK_COLOR_(R32_UINT,            R32_UINT, 4),
    RSX_VK_COLOR_(R8G8_UNORM,          R8G8_UNORM, 2),
    RSX_VK_COLOR_(R8G8_SNORM,          R8G8_SNORM, 2),
    RSX_VK_COLOR_(R8G8_UINT,           R8G8_UINT, 2),
    RSX_VK_COLOR_(R16_FLOAT,           R16_SFLOAT, 2),
    RSX_VK_COLOR_(R16_UNORM,           R16_UNORM, 2),
    RSX_VK_COLOR_(R16_SNORM,           R16_SNORM, 2),
    RSX_VK_COLOR_(R16_UINT,            R16_UINT, 2),
    RSX_VK_COLOR_(R8_UNORM,            R8_UNORM, 1),
    RSX_VK_COLOR_(R8_UINT,             R8_UINT, 1),
    RSX_VK_COLOR_(B5G6R5_UNORM,        R5G6B5_UNORM_PACK16, 2),
    RSX_VK_COLOR_(B5G5R5A1_UNORM,      A1R5G5B5_UNORM_PACK16, 2),
    RSX_VK_COLOR_(B4G4R4A4_UNORM,      A4R4G4B4_UNORM_PACK16, 2),
    [DXGI_FORMAT_A8_UNORM] = {
        VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 1,
        { VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
          VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R } },
    [DXGI_FORMAT_B8G8R8X8_UNORM] = {
        VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 4,
        { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
          VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_ONE } },

    RSX_VK_BC_(BC1_UNORM,      BC1_RGBA_UNORM_BLOCK, 8),
    RSX_VK_BC_(BC1_UNORM_SRGB, BC1_RGBA_SRGB_BLOCK, 8),
    RSX_VK_BC_(BC2_UNORM,      BC2_UNORM_BLOCK, 16),
    RSX_VK_BC_(BC2_UNORM_SRGB, BC2_SRGB_BLOCK, 16),
    RSX_VK_BC_(BC3_UNORM,      BC3_UNORM_BLOCK, 16),
    RSX_VK_BC_(BC3_UNORM_SRGB, BC3_SRGB_BLOCK, 16),
    RSX_VK_BC_(BC4_UNORM,      BC4_UNORM_BLOCK, 8),
    RSX_VK_BC_(BC5_UNORM,      BC5_UNORM_BLOCK, 16),
    RSX_VK_BC_(BC7_UNORM,      BC7_UNORM_BLOCK, 16),
    RSX_VK_BC_(BC7_UNORM_SRGB, BC7_SRGB_BLOCK, 16),

    RSX_VK_DEPTH_(D16_UNORM,            D16_UNORM, RSX_VK_D_, 2),
    RSX_VK_DEPTH_(D32_FLOAT,            D32_SFLOAT, RSX_VK_D_, 4),
    RSX_VK_DEPTH_(D24_UNORM_S8_UINT,    D24_UNORM_S8_UINT, RSX_VK_DS_, 4),
    RSX_VK_DEPTH_(R24G8_TYPELESS,       D24_UNORM_S8_UINT, RSX_VK_DS_, 4),
    RSX_VK_DEPTH_(D32_FLOAT_S8X24_UINT, D32_SFLOAT_S8_UINT, RSX_VK_DS_, 4),
    RSX_VK_DEPTH_(R32G8X24_TYPELESS,    D32_SFLOAT_S8_UINT, RSX_VK_DS_, 4),

    /* For views only: one part of a depth-stencil image. DirectX gives stencil
     * in the second channel, Vulkan in the first. */
    RSX_VK_DEPTH_(R24_UNORM_X8_TYPELESS,    D24_UNORM_S8_UINT, RSX_VK_D_, 4),
    RSX_VK_DEPTH_(R32_FLOAT_X8X24_TYPELESS, D32_SFLOAT_S8_UINT, RSX_VK_D_, 4),
    [DXGI_FORMAT_X24_TYPELESS_G8_UINT] = {
        VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_ASPECT_STENCIL_BIT, 1, 1, 1,
        { VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R,
          VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE } },
    [DXGI_FORMAT_X32_TYPELESS_G8X24_UINT] = {
        VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_ASPECT_STENCIL_BIT, 1, 1, 1,
        { VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R,
          VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE } },
};

#undef RSX_VK_COLOR_
#undef RSX_VK_BC_
#undef RSX_VK_DEPTH_
#undef RSX_VK_D_
#undef RSX_VK_DS_

/* What to use for 24-bit depth with stencil. AMD has no D24 in Vulkan: there it
 * is 32-bit float, so depth in a buffer has other bits than with DirectX.
 * VK_FORMAT_UNDEFINED when the card has neither. */
static inline VkFormat rsx_vk_pick_depth24(const rsx_vk_device* vk)
{
    static const VkFormat list[] = { VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT };
    const VkImageUsageFlags usage =
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    for (uint32_t i = 0; i < sizeof list / sizeof *list; i++) {
        VkImageFormatProperties can;
        if (vk->fn.vkGetPhysicalDeviceImageFormatProperties(vk->physical, list[i], VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, usage, 0, &can) == VK_SUCCESS)
            return list[i];
    }
    return VK_FORMAT_UNDEFINED;
}

/* depth24 comes from rsx_vk_pick_depth24. 0: found, -1: not in the table. */
static inline int rsx_vk_format_find(DXGI_FORMAT dxgi, VkFormat depth24, rsx_vk_format* out)
{
    const size_t i = (size_t)dxgi;
    if (i >= sizeof rsx_vk_format_table / sizeof *rsx_vk_format_table ||
        rsx_vk_format_table[i].format == VK_FORMAT_UNDEFINED)
        return -1;
    *out = rsx_vk_format_table[i];
    if (out->format == VK_FORMAT_D24_UNORM_S8_UINT)
        out->format = depth24;
    return 0;
}

/* Bytes of one block of one aspect in a buffer. */
static inline uint32_t rsx_vk_format_copy_bytes(const rsx_vk_format* f, VkImageAspectFlags aspect)
{
    return aspect == VK_IMAGE_ASPECT_STENCIL_BIT ? 1u : f->block_bytes;
}

/* A DirectX 12 Shader4ComponentMapping on top of the format's own channel order.
 * For sampled views: attachment and storage views must not change channels. */
static inline VkComponentMapping rsx_vk_view_mapping(const rsx_vk_format* f, uint32_t shader4)
{
    const VkComponentSwizzle own[4] = { f->swizzle.r, f->swizzle.g, f->swizzle.b, f->swizzle.a };
    VkComponentSwizzle to[4];
    for (uint32_t c = 0; c < 4; c++) {
        const uint32_t from = (shader4 >> (3 * c)) & 7u;
        if (from >= 4)   /* 4: always 0, 5: always 1 */
            to[c] = from == 5 ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_ZERO;
        else if (own[from] != VK_COMPONENT_SWIZZLE_IDENTITY)
            to[c] = own[from];
        else
            to[c] = (VkComponentSwizzle)(VK_COMPONENT_SWIZZLE_R + from);
    }
    return (VkComponentMapping){ to[0], to[1], to[2], to[3] };
}

#endif /* PS3RECOMP_RSX_VK_FORMAT_H */
