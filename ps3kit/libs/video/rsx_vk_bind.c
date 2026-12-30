/*
 * ps3recomp - Windows live renderer on Vulkan: descriptors, views, samplers,
 * and dynamic constant/storage bindings. See rsx_vk_bind.h.
 */
#include "rsx_vk_bind.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_LOG(...) fprintf(stderr, "[vulkan] " __VA_ARGS__)

#define BIND_DUMMY_BUF_SIZE   ((VkDeviceSize)65536u)
#define BIND_DUMMY_BUF_RANGE  ((VkDeviceSize)4096u)
#define BIND_POOL_SETS        4096u
#define BIND_SAMPLER_HASH_CAP 4096u  /* power of two, 2x RSX_VK_MAX_SAMPLERS */
#define BIND_GFX0_CACHE_CAP   4096u  /* power of two */
#define BIND_TEX_CACHE_CAP    1024u  /* power of two */
#define BIND_CACHE_MAX_PROBE  64u

/* ---------------------------------------------------------------------------
 * Internal cache structures
 * -------------------------------------------------------------------------*/

typedef struct sampler_norm_key {
    uint8_t  min_filter;
    uint8_t  mag_filter;
    uint8_t  mip_filter;
    uint8_t  addr_u;
    uint8_t  addr_v;
    uint8_t  addr_w;
    uint8_t  aniso_enable;
    uint8_t  compare_enable;
    uint8_t  compare_op;
    uint8_t  uses_border;
    uint16_t pad;
    float    max_aniso;
    float    mip_lod_bias;
    float    min_lod;
    float    max_lod;
    float    border_color[4];
} sampler_norm_key;

typedef struct sampler_entry {
    sampler_norm_key key;
    VkSampler        handle;
} sampler_entry;

struct rsx_vk_sampler_cache {
    sampler_entry entries[RSX_VK_MAX_SAMPLERS];
    uint16_t      hash[BIND_SAMPLER_HASH_CAP]; /* 1 + entry index; 0 = empty */
};

typedef struct gfx0_cache_key {
    uint32_t     per_unit;
    uint32_t     pad;
    VkImageView  ps_tex[RSX_VK_PS_TEX_SLOTS];
    VkSampler    ps_smp[RSX_VK_PS_TEX_SLOTS];
    VkImageView  vs_tex[RSX_VK_VS_TEX_SLOTS];
    VkBuffer     dyn_buf[RSX_VK_GFX_DYN_COUNT];
    VkDeviceSize dyn_range[RSX_VK_GFX_DYN_COUNT];
} gfx0_cache_key;

typedef struct gfx0_cache_slot {
    uint32_t        gen;
    uint32_t        pad;
    uint64_t        hash;
    gfx0_cache_key  key;
    VkDescriptorSet set;
} gfx0_cache_slot;

typedef struct tex_cache_key {
    VkImageView views[RSX_VK_PS_TEX_SLOTS];
} tex_cache_key;

typedef struct tex_cache_slot {
    uint32_t        gen;
    uint32_t        pad;
    uint64_t        hash;
    tex_cache_key   key;
    VkDescriptorSet set;
} tex_cache_slot;

struct rsx_vk_frame_cache {
    gfx0_cache_slot gfx0[BIND_GFX0_CACHE_CAP];
    tex_cache_slot  cube[BIND_TEX_CACHE_CAP];
    tex_cache_slot  tex3d[BIND_TEX_CACHE_CAP];
};

/* ---------------------------------------------------------------------------
 * Helpers
 * -------------------------------------------------------------------------*/

static int bind_fail(const char* what, VkResult r)
{
    const char* name = "VK_ERROR_(other)";
    switch (r) {
    case VK_ERROR_OUT_OF_HOST_MEMORY:   name = "VK_ERROR_OUT_OF_HOST_MEMORY"; break;
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: name = "VK_ERROR_OUT_OF_DEVICE_MEMORY"; break;
    case VK_ERROR_TOO_MANY_OBJECTS:     name = "VK_ERROR_TOO_MANY_OBJECTS"; break;
    case VK_ERROR_OUT_OF_POOL_MEMORY:   name = "VK_ERROR_OUT_OF_POOL_MEMORY"; break;
    case VK_ERROR_FRAGMENTED_POOL:      name = "VK_ERROR_FRAGMENTED_POOL"; break;
    case VK_ERROR_DEVICE_LOST:          name = "VK_ERROR_DEVICE_LOST"; break;
    default: break;
    }
    VK_LOG("bind: %s failed: %s (VkResult %d)\n", what, name, (int)r);
    fflush(stderr);
    return -1;
}

static uint64_t bind_fnv1a(const void* data, size_t size)
{
    const uint8_t* p = (const uint8_t*)data;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h ? h : 1ull;
}

static float bind_canon_float(float v)
{
    if (isnan(v)) return 0.0f;
    return (v == 0.0f) ? 0.0f : v;
}

static VkDeviceSize bind_align_up(VkDeviceSize v, VkDeviceSize a)
{
    if (a <= 1u) return v;
    return ((v + a - 1u) / a) * a;
}

static VkSamplerAddressMode bind_wrap_mode(const rsx_vk_device* vk, uint8_t w)
{
    switch (w & 0xFu) {
    case 1u: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2u: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 3u: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 4u: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 5u: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 6u:
    case 7u:
    case 8u:
        return vk->has_mirror_clamp_to_edge
            ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE
            : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

VkDeviceSize rsx_vk_bind_ubo_align(const rsx_vk_bind* b)
{
    if (!b || !b->vk) return 256u;
    const VkDeviceSize a = b->vk->props.limits.minUniformBufferOffsetAlignment;
    return a ? a : 1u;
}

VkDeviceSize rsx_vk_bind_ssbo_align(const rsx_vk_bind* b)
{
    if (!b || !b->vk) return 256u;
    const VkDeviceSize a = b->vk->props.limits.minStorageBufferOffsetAlignment;
    return a ? a : 1u;
}

VkImageView rsx_vk_bind_dummy_view(const rsx_vk_bind* b, rsx_vk_tex_dim dim)
{
    if (!b) return VK_NULL_HANDLE;
    switch (dim) {
    case RSX_VK_DIM_CUBE: return b->dummy_view_cube;
    case RSX_VK_DIM_3D:   return b->dummy_view_3d;
    default:              return b->dummy_view_2d;
    }
}

static VkImageView bind_empty_view(const rsx_vk_bind* b, rsx_vk_tex_dim dim)
{
    if (b->vk->has_null_descriptor)
        return VK_NULL_HANDLE;
    return rsx_vk_bind_dummy_view(b, dim);
}

/* ---------------------------------------------------------------------------
 * Image views
 * -------------------------------------------------------------------------*/

int rsx_vk_view_make(rsx_vk_memory* mem, const rsx_vk_image* img,
                     const rsx_vk_view_desc* d, VkImageView* out)
{
    if (!mem || !mem->vk || !mem->vk->device || !img || !img->handle || !d || !out)
        return -1;
    *out = VK_NULL_HANDLE;

    rsx_vk_format fmt = img->format;
    if (d->format != DXGI_FORMAT_UNKNOWN) {
        if (rsx_vk_format_find(d->format, mem->depth24, &fmt) != 0) {
            VK_LOG("view refused: unsupported DXGI format %d\n", (int)d->format);
            return -1;
        }
    }

    VkImageAspectFlags asp = d->aspect ? d->aspect : fmt.aspects;
    if (d->use == RSX_VK_VIEW_SAMPLED) {
        const VkImageAspectFlags ds = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        if ((asp & ds) == ds)
            asp = VK_IMAGE_ASPECT_DEPTH_BIT;
    } else if (d->use == RSX_VK_VIEW_DSV && d->aspect == 0) {
        asp = img->format.aspects;
    }
    if (!asp || (asp & img->format.aspects) != asp) {
        VK_LOG("view refused: aspect 0x%X incompatible with image aspects 0x%X\n",
               (unsigned)asp, (unsigned)img->format.aspects);
        return -1;
    }
    if (d->base_mip >= img->mips) {
        VK_LOG("view refused: base_mip %u >= image mips %u\n", d->base_mip, img->mips);
        return -1;
    }
    const uint32_t mip_count = d->mip_count ? d->mip_count : (img->mips - d->base_mip);
    if (mip_count == 0 || mip_count > img->mips - d->base_mip) {
        VK_LOG("view refused: mip range [%u, +%u) exceeds image mips %u\n",
               d->base_mip, mip_count, img->mips);
        return -1;
    }

    uint32_t base_layer = d->base_layer;
    uint32_t layer_count = d->layer_count;
    if (d->type == VK_IMAGE_VIEW_TYPE_3D) {
        base_layer = 0;
        layer_count = 1;
    } else if (d->type == VK_IMAGE_VIEW_TYPE_CUBE) {
        if (layer_count == 0) layer_count = 6u;
        if (layer_count != 6u || base_layer > img->layers || 6u > img->layers - base_layer) {
            VK_LOG("view refused: cube view needs 6 layers (base %u, count %u, image layers %u)\n",
                   base_layer, layer_count, img->layers);
            return -1;
        }
    } else {
        if (base_layer >= img->layers) {
            VK_LOG("view refused: base_layer %u >= image layers %u\n", base_layer, img->layers);
            return -1;
        }
        if (layer_count == 0) layer_count = img->layers - base_layer;
        if (layer_count > img->layers - base_layer) {
            VK_LOG("view refused: layer range [%u, +%u) exceeds image layers %u\n",
                   base_layer, layer_count, img->layers);
            return -1;
        }
    }

    VkComponentMapping swz = {
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY
    };
    if (d->use == RSX_VK_VIEW_SAMPLED) {
        swz = d->has_shader4 ? rsx_vk_view_mapping(&fmt, d->shader4) : fmt.swizzle;
    }

    VkImageViewCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img->handle,
        .viewType = d->type,
        .format = fmt.format,
        .components = swz,
        .subresourceRange = {
            .aspectMask = asp,
            .baseMipLevel = d->base_mip,
            .levelCount = mip_count,
            .baseArrayLayer = base_layer,
            .layerCount = layer_count,
        },
    };
    VkResult r = mem->vk->fn.vkCreateImageView(mem->vk->device, &ci, NULL, out);
    if (r != VK_SUCCESS) {
        *out = VK_NULL_HANDLE;
        return bind_fail("vkCreateImageView", r);
    }
    return 0;
}

void rsx_vk_view_free(rsx_vk_device* vk, VkImageView* view)
{
    if (vk && vk->device && view && *view) {
        vk->fn.vkDestroyImageView(vk->device, *view, NULL);
        *view = VK_NULL_HANDLE;
    }
}

/* ---------------------------------------------------------------------------
 * Samplers (deduplicated cache)
 * -------------------------------------------------------------------------*/

static void bind_norm_sampler(const rsx_vk_device* vk, const rsx_vk_sampler_desc* d,
                              sampler_norm_key* out)
{
    memset(out, 0, sizeof *out);
    out->min_filter = d->min_filter ? 1u : 0u;
    out->mag_filter = d->mag_filter ? 1u : 0u;
    out->mip_filter = d->mip_filter ? 1u : 0u;
    out->addr_u = (uint8_t)bind_wrap_mode(vk, d->wrap_u);
    out->addr_v = (uint8_t)bind_wrap_mode(vk, d->wrap_v);
    out->addr_w = (uint8_t)bind_wrap_mode(vk, d->wrap_w);
    out->compare_enable = d->compare_enable ? 1u : 0u;
    out->compare_op = out->compare_enable ? (d->compare_op & 7u) : 0u;

    if (vk->has_anisotropy && d->max_aniso > 1u) {
        float a = (float)d->max_aniso;
        const float lim = vk->props.limits.maxSamplerAnisotropy;
        if (a > lim) a = lim;
        if (a > 1.0f) {
            out->aniso_enable = 1u;
            out->max_aniso = a;
        } else {
            out->max_aniso = 1.0f;
        }
    } else {
        out->max_aniso = 1.0f;
    }

    float bias = bind_canon_float(d->mip_lod_bias);
    const float max_bias = vk->props.limits.maxSamplerLodBias;
    if (bias < -max_bias) bias = -max_bias;
    if (bias >  max_bias) bias =  max_bias;
    out->mip_lod_bias = bind_canon_float(bias);

    float min_lod = bind_canon_float(d->min_lod);
    if (min_lod < 0.0f) min_lod = 0.0f;
    float max_lod = bind_canon_float(d->max_lod);
    if (max_lod < min_lod) max_lod = min_lod;
    out->min_lod = min_lod;
    out->max_lod = max_lod;

    out->uses_border = (out->addr_u == (uint8_t)VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                        out->addr_v == (uint8_t)VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                        out->addr_w == (uint8_t)VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) ? 1u : 0u;
    if (out->uses_border) {
        for (uint32_t i = 0; i < 4u; i++)
            out->border_color[i] = bind_canon_float(d->border_color[i]);
    }
}

static VkBorderColor bind_pick_border(rsx_vk_bind* b, const float c[4], int* use_custom)
{
    *use_custom = 0;
    if (c[0] == 0.0f && c[1] == 0.0f && c[2] == 0.0f) {
        if (c[3] == 0.0f) return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        if (c[3] == 1.0f) return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    }
    if (c[0] == 1.0f && c[1] == 1.0f && c[2] == 1.0f && c[3] == 1.0f)
        return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;

    if (b->vk->has_custom_border_color &&
        b->custom_border_count < b->vk->max_custom_border_samplers) {
        *use_custom = 1;
        return VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
    }
    if (b->vk->has_custom_border_color && !b->custom_border_full_logged) {
        b->custom_border_full_logged = 1;
        VK_LOG("bind: custom border sampler limit (%u) reached, falling back to standard border\n",
               b->vk->max_custom_border_samplers);
    }
    if (c[3] < 0.5f)
        return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    return (c[0] + c[1] + c[2] >= 1.5f)
        ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
        : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
}

VkSampler rsx_vk_sampler_get(rsx_vk_bind* b, const rsx_vk_sampler_desc* d)
{
    if (!b || !b->vk || !b->vk->device || !b->samplers)
        return VK_NULL_HANDLE;
    if (!d)
        return b->default_sampler;

    sampler_norm_key key;
    bind_norm_sampler(b->vk, d, &key);
    const uint32_t mask = BIND_SAMPLER_HASH_CAP - 1u;
    const uint32_t h0 = (uint32_t)(bind_fnv1a(&key, sizeof key) & mask);

    AcquireSRWLockExclusive(&b->sampler_lock);
    uint32_t slot = h0;
    while (b->samplers->hash[slot]) {
        const uint32_t idx = (uint32_t)b->samplers->hash[slot] - 1u;
        if (memcmp(&b->samplers->entries[idx].key, &key, sizeof key) == 0) {
            const VkSampler found = b->samplers->entries[idx].handle;
            ReleaseSRWLockExclusive(&b->sampler_lock);
            return found;
        }
        slot = (slot + 1u) & mask;
    }

    if (b->sampler_count >= RSX_VK_MAX_SAMPLERS) {
        if (!b->sampler_full_logged) {
            b->sampler_full_logged = 1;
            VK_LOG("bind: sampler cache full (%u states), returning default sampler\n",
                   RSX_VK_MAX_SAMPLERS);
        }
        ReleaseSRWLockExclusive(&b->sampler_lock);
        return b->default_sampler;
    }

    int use_custom = 0;
    VkBorderColor border = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (key.uses_border)
        border = bind_pick_border(b, key.border_color, &use_custom);

    VkSamplerCustomBorderColorCreateInfoEXT cbc = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT,
        .customBorderColor = { .float32 = { key.border_color[0], key.border_color[1],
                                            key.border_color[2], key.border_color[3] } },
        .format = VK_FORMAT_UNDEFINED,
    };
    VkSamplerCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = use_custom ? &cbc : NULL,
        .magFilter = key.mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = key.min_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = key.mip_filter ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = (VkSamplerAddressMode)key.addr_u,
        .addressModeV = (VkSamplerAddressMode)key.addr_v,
        .addressModeW = (VkSamplerAddressMode)key.addr_w,
        .mipLodBias = key.mip_lod_bias,
        .anisotropyEnable = key.aniso_enable ? VK_TRUE : VK_FALSE,
        .maxAnisotropy = key.max_aniso,
        .compareEnable = key.compare_enable ? VK_TRUE : VK_FALSE,
        .compareOp = (VkCompareOp)key.compare_op,
        .minLod = key.min_lod,
        .maxLod = key.max_lod,
        .borderColor = border,
        .unnormalizedCoordinates = VK_FALSE,
    };
    VkSampler smp = VK_NULL_HANDLE;
    VkResult r = b->vk->fn.vkCreateSampler(b->vk->device, &ci, NULL, &smp);
    if (r != VK_SUCCESS) {
        ReleaseSRWLockExclusive(&b->sampler_lock);
        bind_fail("vkCreateSampler", r);
        return b->default_sampler;
    }
    const uint32_t idx = b->sampler_count++;
    b->samplers->entries[idx].key = key;
    b->samplers->entries[idx].handle = smp;
    b->samplers->hash[slot] = (uint16_t)(idx + 1u);
    if (use_custom)
        b->custom_border_count++;
    ReleaseSRWLockExclusive(&b->sampler_lock);
    return smp;
}

/* ---------------------------------------------------------------------------
 * Layouts and dummy resources
 * -------------------------------------------------------------------------*/

static int bind_make_dsl(rsx_vk_device* vk, uint32_t count,
                         const VkDescriptorSetLayoutBinding* bindings,
                         const char* tag, VkDescriptorSetLayout* out)
{
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = count, .pBindings = bindings,
    };
    VkResult r = vk->fn.vkCreateDescriptorSetLayout(vk->device, &dci, NULL, out);
    return (r == VK_SUCCESS) ? 0 : bind_fail(tag, r);
}

static int bind_make_pl(rsx_vk_device* vk, uint32_t set_count,
                        const VkDescriptorSetLayout* sets,
                        VkShaderStageFlags push_stages, uint32_t push_size,
                        const char* tag, VkPipelineLayout* out)
{
    const VkPushConstantRange pc = { push_stages, 0, push_size };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = set_count, .pSetLayouts = sets,
        .pushConstantRangeCount = push_size ? 1u : 0u,
        .pPushConstantRanges = push_size ? &pc : NULL,
    };
    VkResult r = vk->fn.vkCreatePipelineLayout(vk->device, &plci, NULL, out);
    return (r == VK_SUCCESS) ? 0 : bind_fail(tag, r);
}

static int bind_make_gfx0_dsl(rsx_vk_bind* b, int per_unit, const char* tag,
                              VkDescriptorSetLayout* out)
{
    VkDescriptorSetLayoutBinding bindings[32];
    uint32_t n = 0;
    bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_PS_CB1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_PS_CB2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    if (per_unit) {
        for (uint32_t i = 0; i < RSX_VK_PS_TEX_SLOTS; i++)
            bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_PS_TEX_BASE + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    } else {
        bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_PS_TEX_BASE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_VK_PS_TEX_SLOTS, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    }
    bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_PS_SMP_BASE, VK_DESCRIPTOR_TYPE_SAMPLER, RSX_VK_PS_TEX_SLOTS, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_VS_CB0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL };
    bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_VS_CB3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL };
    bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_VS_CB4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL };
    for (uint32_t i = 0; i < RSX_VK_VS_TEX_SLOTS; i++)
        bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_VS_TEX_BASE + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL };
    bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_VS_RAW_VB,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL };
    bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_VS_RAW_TAB, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL };
    for (uint32_t i = 0; i < RSX_VK_VS_TEX_SLOTS; i++)
        bindings[n++] = (VkDescriptorSetLayoutBinding){ RSX_VK_BIND_VS_SMP_BASE + i, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_VERTEX_BIT, &b->vs_sampler };
    return bind_make_dsl(b->vk, n, bindings, tag, out);
}

static int bind_create_layouts(rsx_vk_bind* b)
{
    rsx_vk_device* vk = b->vk;
    VkResult r;

    /* Immutable vertex texture sampler (point/clamp) and default pixel sampler (linear/clamp). */
    VkSamplerCreateInfo vs_sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxAnisotropy = 1.0f, .maxLod = VK_LOD_CLAMP_NONE,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
    };
    r = vk->fn.vkCreateSampler(vk->device, &vs_sci, NULL, &b->vs_sampler);
    if (r != VK_SUCCESS) return bind_fail("vkCreateSampler (vs_sampler)", r);

    VkSamplerCreateInfo def_sci = vs_sci;
    def_sci.magFilter = VK_FILTER_LINEAR; def_sci.minFilter = VK_FILTER_LINEAR;
    def_sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    r = vk->fn.vkCreateSampler(vk->device, &def_sci, NULL, &b->default_sampler);
    if (r != VK_SUCCESS) return bind_fail("vkCreateSampler (default_sampler)", r);

    if (bind_make_gfx0_dsl(b, 0, "vkCreateDescriptorSetLayout (gfx_array_0)", &b->dsl_gfx_array_0) != 0 ||
        bind_make_gfx0_dsl(b, 1, "vkCreateDescriptorSetLayout (gfx_unit_0)",  &b->dsl_gfx_unit_0)  != 0)
        return -1;

    const VkDescriptorSetLayoutBinding ps_arr_b = {
        RSX_VK_BIND_PS_TEX_BASE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        RSX_VK_PS_TEX_SLOTS, VK_SHADER_STAGE_FRAGMENT_BIT, NULL
    };
    const VkDescriptorSetLayoutBinding cs_img_b[4] = {
        { RSX_VK_BIND_CS_CB0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { RSX_VK_BIND_CS_T0,  VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { RSX_VK_BIND_CS_S0,  VK_DESCRIPTOR_TYPE_SAMPLER,                1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { RSX_VK_BIND_CS_U0,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
    };
    const VkDescriptorSetLayoutBinding cs_buf_b[4] = {
        { RSX_VK_BIND_CS_CB0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { RSX_VK_BIND_CS_T0,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { RSX_VK_BIND_CS_T1,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { RSX_VK_BIND_CS_U0,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
    };
    if (bind_make_dsl(vk, 1, &ps_arr_b, "vkCreateDescriptorSetLayout (ps_tex_array)", &b->dsl_ps_tex_array) != 0 ||
        bind_make_dsl(vk, 4, cs_img_b,  "vkCreateDescriptorSetLayout (cs_img)",       &b->dsl_cs_img)       != 0 ||
        bind_make_dsl(vk, 4, cs_buf_b,  "vkCreateDescriptorSetLayout (cs_buf)",       &b->dsl_cs_buf)       != 0)
        return -1;

    const uint32_t max_push = vk->props.limits.maxPushConstantsSize & ~3u;
    b->gfx_push_size    = (max_push < 144u ? max_push : 144u);
    b->cs_img_push_size = (max_push < 128u ? max_push : 128u);
    b->cs_buf_push_size = (max_push < 160u ? max_push : 160u);

    const VkShaderStageFlags gfx_st = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    const VkDescriptorSetLayout arr_sets[3] = { b->dsl_gfx_array_0, b->dsl_ps_tex_array, b->dsl_ps_tex_array };
    if (bind_make_pl(vk, 3, arr_sets,           gfx_st, b->gfx_push_size,    "vkCreatePipelineLayout (gfx_array)", &b->layout_gfx_array) != 0 ||
        bind_make_pl(vk, 1, &b->dsl_gfx_unit_0, gfx_st, b->gfx_push_size,    "vkCreatePipelineLayout (gfx_unit)",  &b->layout_gfx_unit)  != 0 ||
        bind_make_pl(vk, 1, &b->dsl_cs_img, VK_SHADER_STAGE_COMPUTE_BIT, b->cs_img_push_size, "vkCreatePipelineLayout (cs_img)", &b->layout_cs_img) != 0 ||
        bind_make_pl(vk, 1, &b->dsl_cs_buf, VK_SHADER_STAGE_COMPUTE_BIT, b->cs_buf_push_size, "vkCreatePipelineLayout (cs_buf)", &b->layout_cs_buf) != 0)
        return -1;
    return 0;
}

static int bind_create_dummies(rsx_vk_bind* b)
{
    rsx_vk_memory* m = b->mem;
    rsx_vk_device* vk = b->vk;

    const rsx_vk_image_desc d2d = {
        DXGI_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D, 1, 1, 1, 1, 1,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0
    };
    const rsx_vk_image_desc dcube = {
        DXGI_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D, 1, 1, 1, 1, 6,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT
    };
    const rsx_vk_image_desc d3d = {
        DXGI_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_3D, 1, 1, 1, 1, 1,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0
    };
    if (rsx_vk_image_make(m, &d2d,   &b->dummy_img_2d)   != 0 ||
        rsx_vk_image_make(m, &dcube, &b->dummy_img_cube) != 0 ||
        rsx_vk_image_make(m, &d3d,   &b->dummy_img_3d)   != 0)
        return -1;

    if (rsx_vk_buffer_make(m, BIND_DUMMY_BUF_SIZE,
                           VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                           VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           RSX_VK_MEM_DEVICE, &b->dummy_buf) != 0)
        return -1;

    /* Upload 1x1 white pixels (and 64 KB zeros for dummy_buf) in one submit. */
    rsx_vk_buffer stage = {0};
    const VkDeviceSize stage_size = BIND_DUMMY_BUF_SIZE + 64u;
    if (rsx_vk_buffer_make(m, stage_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                           RSX_VK_MEM_UPLOAD, &stage) != 0)
        return -1;
    memset(stage.mapped, 0, (size_t)BIND_DUMMY_BUF_SIZE);
    static const uint8_t white6[24] = {
        255,255,255,255, 255,255,255,255, 255,255,255,255,
        255,255,255,255, 255,255,255,255, 255,255,255,255
    };
    memcpy((uint8_t*)stage.mapped + BIND_DUMMY_BUF_SIZE, white6, sizeof white6);
    if (rsx_vk_buffer_flush(m, &stage, 0, stage_size) != 0) {
        rsx_vk_buffer_free(m, &stage);
        return -1;
    }

    rsx_vk_oneshot os = {0};
    if (rsx_vk_oneshot_begin(vk, &os) != 0) {
        rsx_vk_buffer_free(m, &stage);
        return -1;
    }

    VkBufferCopy bcopy = { 0, 0, BIND_DUMMY_BUF_SIZE };
    vk->fn.vkCmdCopyBuffer(os.cmd, stage.handle, b->dummy_buf.handle, 1, &bcopy);
    rsx_vk_cmd_buffer_barrier(vk, os.cmd, &b->dummy_buf,
        VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

    rsx_vk_cmd_image_layout(vk, os.cmd, &b->dummy_img_2d,   NULL, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    rsx_vk_cmd_image_layout(vk, os.cmd, &b->dummy_img_cube, NULL, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    rsx_vk_cmd_image_layout(vk, os.cmd, &b->dummy_img_3d,   NULL, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    VkBufferImageCopy reg2d = { .bufferOffset = BIND_DUMMY_BUF_SIZE, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 1, 1, 1 } };
    VkBufferImageCopy regcb = { .bufferOffset = BIND_DUMMY_BUF_SIZE, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 6 }, .imageExtent = { 1, 1, 1 } };
    VkBufferImageCopy reg3d = { .bufferOffset = BIND_DUMMY_BUF_SIZE, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 1, 1, 1 } };
    rsx_vk_cmd_image_upload(vk, os.cmd, &stage, &b->dummy_img_2d,   1, &reg2d);
    rsx_vk_cmd_image_upload(vk, os.cmd, &stage, &b->dummy_img_cube, 1, &regcb);
    rsx_vk_cmd_image_upload(vk, os.cmd, &stage, &b->dummy_img_3d,   1, &reg3d);

    rsx_vk_cmd_image_layout(vk, os.cmd, &b->dummy_img_2d,   NULL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    rsx_vk_cmd_image_layout(vk, os.cmd, &b->dummy_img_cube, NULL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    rsx_vk_cmd_image_layout(vk, os.cmd, &b->dummy_img_3d,   NULL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    const int rc = rsx_vk_oneshot_finish(vk, &os);
    rsx_vk_buffer_free(m, &stage);
    if (rc != 0)
        return -1;

    const rsx_vk_view_desc v2d = { DXGI_FORMAT_UNKNOWN, VK_IMAGE_VIEW_TYPE_2D,   RSX_VK_VIEW_SAMPLED, 0, 0, 1, 0, 1, 0, 0 };
    const rsx_vk_view_desc vcb = { DXGI_FORMAT_UNKNOWN, VK_IMAGE_VIEW_TYPE_CUBE, RSX_VK_VIEW_SAMPLED, 0, 0, 1, 0, 6, 0, 0 };
    const rsx_vk_view_desc v3d = { DXGI_FORMAT_UNKNOWN, VK_IMAGE_VIEW_TYPE_3D,   RSX_VK_VIEW_SAMPLED, 0, 0, 1, 0, 1, 0, 0 };
    if (rsx_vk_view_make(m, &b->dummy_img_2d,   &v2d, &b->dummy_view_2d)   != 0 ||
        rsx_vk_view_make(m, &b->dummy_img_cube, &vcb, &b->dummy_view_cube) != 0 ||
        rsx_vk_view_make(m, &b->dummy_img_3d,   &v3d, &b->dummy_view_3d)   != 0)
        return -1;
    return 0;
}

/* ---------------------------------------------------------------------------
 * Per-frame descriptor pools
 * -------------------------------------------------------------------------*/

static int bind_pool_add(rsx_vk_bind* b, rsx_vk_bind_frame* f)
{
    if (f->pool_count >= RSX_VK_BIND_MAX_POOLS) {
        VK_LOG("bind: descriptor pool chunk limit (%u) reached\n", RSX_VK_BIND_MAX_POOLS);
        return -1;
    }
    const VkDescriptorPoolSize sizes[5] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, BIND_POOL_SETS * 5u },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, BIND_POOL_SETS * 3u },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,          BIND_POOL_SETS * 20u },
        { VK_DESCRIPTOR_TYPE_SAMPLER,                BIND_POOL_SETS * 20u },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          BIND_POOL_SETS },
    };
    VkDescriptorPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = BIND_POOL_SETS,
        .poolSizeCount = 5,
        .pPoolSizes = sizes,
    };
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkResult r = b->vk->fn.vkCreateDescriptorPool(b->vk->device, &pci, NULL, &pool);
    if (r != VK_SUCCESS)
        return bind_fail("vkCreateDescriptorPool", r);
    f->pools[f->pool_count++] = pool;
    return 0;
}

static int bind_alloc_set(rsx_vk_bind* b, rsx_vk_bind_frame* f,
                          VkDescriptorSetLayout layout, VkDescriptorSet* out)
{
    *out = VK_NULL_HANDLE;
    for (;;) {
        if (f->active_pool >= f->pool_count && bind_pool_add(b, f) != 0)
            return -1;
        VkDescriptorSetAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = f->pools[f->active_pool],
            .descriptorSetCount = 1,
            .pSetLayouts = &layout,
        };
        VkResult r = b->vk->fn.vkAllocateDescriptorSets(b->vk->device, &ai, out);
        if (r == VK_SUCCESS) {
            f->sets_allocated++;
            return 0;
        }
        if (r == VK_ERROR_OUT_OF_POOL_MEMORY || r == VK_ERROR_FRAGMENTED_POOL) {
            f->active_pool++;
            continue;
        }
        return bind_fail("vkAllocateDescriptorSets", r);
    }
}

/* ---------------------------------------------------------------------------
 * Lifecycle
 * -------------------------------------------------------------------------*/

int rsx_vk_bind_init(rsx_vk_bind* b, rsx_vk_memory* mem)
{
    memset(b, 0, sizeof *b);
    if (!mem || !mem->vk || !mem->vk->device) {
        VK_LOG("bind: there is no device or memory allocator\n");
        return -1;
    }
    b->vk = mem->vk;
    b->mem = mem;
    InitializeSRWLock(&b->sampler_lock);

    b->samplers = (rsx_vk_sampler_cache*)calloc(1, sizeof *b->samplers);
    if (!b->samplers) {
        VK_LOG("bind: out of memory for sampler cache\n");
        return -1;
    }
    if (bind_create_layouts(b) != 0 || bind_create_dummies(b) != 0) {
        rsx_vk_bind_shutdown(b);
        return -1;
    }
    for (uint32_t i = 0; i < RSX_VK_FRAMES; i++) {
        b->frames[i].cache = (rsx_vk_frame_cache*)calloc(1, sizeof *b->frames[i].cache);
        if (!b->frames[i].cache || bind_pool_add(b, &b->frames[i]) != 0) {
            rsx_vk_bind_shutdown(b);
            return -1;
        }
        b->frames[i].cache_gen = 1u;
    }
    return 0;
}

void rsx_vk_bind_shutdown(rsx_vk_bind* b)
{
    if (!b) return;
    rsx_vk_device* vk = b->vk;
    if (vk && vk->device) {
        vk->fn.vkDeviceWaitIdle(vk->device);

        for (uint32_t f = 0; f < RSX_VK_FRAMES; f++) {
            for (uint32_t p = 0; p < b->frames[f].pool_count; p++) {
                if (b->frames[f].pools[p])
                    vk->fn.vkDestroyDescriptorPool(vk->device, b->frames[f].pools[p], NULL);
            }
            free(b->frames[f].cache);
        }

        if (b->layout_gfx_array) vk->fn.vkDestroyPipelineLayout(vk->device, b->layout_gfx_array, NULL);
        if (b->layout_gfx_unit)  vk->fn.vkDestroyPipelineLayout(vk->device, b->layout_gfx_unit, NULL);
        if (b->layout_cs_img)    vk->fn.vkDestroyPipelineLayout(vk->device, b->layout_cs_img, NULL);
        if (b->layout_cs_buf)    vk->fn.vkDestroyPipelineLayout(vk->device, b->layout_cs_buf, NULL);

        if (b->dsl_gfx_array_0)  vk->fn.vkDestroyDescriptorSetLayout(vk->device, b->dsl_gfx_array_0, NULL);
        if (b->dsl_gfx_unit_0)   vk->fn.vkDestroyDescriptorSetLayout(vk->device, b->dsl_gfx_unit_0, NULL);
        if (b->dsl_ps_tex_array) vk->fn.vkDestroyDescriptorSetLayout(vk->device, b->dsl_ps_tex_array, NULL);
        if (b->dsl_cs_img)       vk->fn.vkDestroyDescriptorSetLayout(vk->device, b->dsl_cs_img, NULL);
        if (b->dsl_cs_buf)       vk->fn.vkDestroyDescriptorSetLayout(vk->device, b->dsl_cs_buf, NULL);

        if (b->samplers) {
            for (uint32_t i = 0; i < b->sampler_count; i++) {
                if (b->samplers->entries[i].handle)
                    vk->fn.vkDestroySampler(vk->device, b->samplers->entries[i].handle, NULL);
            }
        }
        if (b->default_sampler) vk->fn.vkDestroySampler(vk->device, b->default_sampler, NULL);
        if (b->vs_sampler)      vk->fn.vkDestroySampler(vk->device, b->vs_sampler, NULL);

        rsx_vk_view_free(vk, &b->dummy_view_2d);
        rsx_vk_view_free(vk, &b->dummy_view_cube);
        rsx_vk_view_free(vk, &b->dummy_view_3d);
        if (b->mem) {
            rsx_vk_image_free(b->mem, &b->dummy_img_2d);
            rsx_vk_image_free(b->mem, &b->dummy_img_cube);
            rsx_vk_image_free(b->mem, &b->dummy_img_3d);
            rsx_vk_buffer_free(b->mem, &b->dummy_buf);
        }
    } else {
        for (uint32_t f = 0; f < RSX_VK_FRAMES; f++)
            free(b->frames[f].cache);
    }
    free(b->samplers);
    memset(b, 0, sizeof *b);
}

int rsx_vk_bind_begin_frame(rsx_vk_bind* b, uint32_t frame_idx)
{
    if (!b || !b->vk || !b->vk->device || frame_idx >= RSX_VK_FRAMES)
        return -1;
    rsx_vk_bind_frame* f = &b->frames[frame_idx];
    for (uint32_t p = 0; p < f->pool_count; p++) {
        VkResult r = b->vk->fn.vkResetDescriptorPool(b->vk->device, f->pools[p], 0);
        if (r != VK_SUCCESS)
            return bind_fail("vkResetDescriptorPool", r);
    }
    f->active_pool = 0;
    f->sets_allocated = 0;
    f->sets_reused = 0;
    if (++f->cache_gen == 0u) {
        memset(f->cache, 0, sizeof *f->cache);
        f->cache_gen = 1u;
    }
    b->current_frame = frame_idx;
    return 0;
}

/* ---------------------------------------------------------------------------
 * Buffer validation + within-frame descriptor caching
 * -------------------------------------------------------------------------*/

static int bind_resolve_buf(const rsx_vk_bind* b, const rsx_vk_buf_bind* in,
                            int is_ssbo, VkBuffer* out_buf,
                            VkDeviceSize* out_range, uint32_t* out_dyn_off)
{
    if (!in || in->buffer == VK_NULL_HANDLE || in->range == 0u) {
        *out_buf = b->dummy_buf.handle;
        *out_range = BIND_DUMMY_BUF_RANGE;
        *out_dyn_off = 0u;
        return 0;
    }
    const VkDeviceSize align = is_ssbo ? rsx_vk_bind_ssbo_align(b) : rsx_vk_bind_ubo_align(b);
    const VkDeviceSize max_range = is_ssbo
        ? (VkDeviceSize)b->vk->props.limits.maxStorageBufferRange
        : (VkDeviceSize)b->vk->props.limits.maxUniformBufferRange;
    if ((in->offset % align) != 0u) {
        VK_LOG("bind: %s dynamic offset %llu is not aligned to %llu\n",
               is_ssbo ? "SSBO" : "UBO", (unsigned long long)in->offset, (unsigned long long)align);
        return -1;
    }
    if (in->offset > (VkDeviceSize)UINT32_MAX) {
        VK_LOG("bind: dynamic offset %llu exceeds 32-bit Vulkan limit\n",
               (unsigned long long)in->offset);
        return -1;
    }
    if (in->range > max_range) {
        VK_LOG("bind: %s range %llu exceeds device limit %llu\n",
               is_ssbo ? "SSBO" : "UBO", (unsigned long long)in->range, (unsigned long long)max_range);
        return -1;
    }
    *out_buf = in->buffer;
    *out_range = in->range;
    *out_dyn_off = (uint32_t)in->offset;
    return 0;
}

static int bind_get_tex_array_set(rsx_vk_bind* b, rsx_vk_bind_frame* f,
                                  tex_cache_slot* table, const VkImageView views[RSX_VK_PS_TEX_SLOTS],
                                  VkDescriptorSet* out)
{
    tex_cache_key key;
    memcpy(key.views, views, sizeof key.views);
    const uint64_t h = bind_fnv1a(&key, sizeof key);
    const uint32_t mask = BIND_TEX_CACHE_CAP - 1u;
    uint32_t empty_slot = UINT32_MAX;

    for (uint32_t p = 0; p < BIND_CACHE_MAX_PROBE; p++) {
        const uint32_t idx = ((uint32_t)h + p) & mask;
        tex_cache_slot* s = &table[idx];
        if (s->gen != f->cache_gen) {
            empty_slot = idx;
            break;
        }
        if (s->hash == h && memcmp(&s->key, &key, sizeof key) == 0) {
            f->sets_reused++;
            *out = s->set;
            return 0;
        }
    }

    if (bind_alloc_set(b, f, b->dsl_ps_tex_array, out) != 0)
        return -1;

    VkDescriptorImageInfo imgs[RSX_VK_PS_TEX_SLOTS];
    for (uint32_t i = 0; i < RSX_VK_PS_TEX_SLOTS; i++) {
        imgs[i].sampler = VK_NULL_HANDLE;
        imgs[i].imageView = views[i];
        imgs[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = *out,
        .dstBinding = RSX_VK_BIND_PS_TEX_BASE,
        .descriptorCount = RSX_VK_PS_TEX_SLOTS,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = imgs,
    };
    b->vk->fn.vkUpdateDescriptorSets(b->vk->device, 1, &w, 0, NULL);

    if (empty_slot != UINT32_MAX) {
        tex_cache_slot* s = &table[empty_slot];
        s->gen = f->cache_gen;
        s->hash = h;
        s->key = key;
        s->set = *out;
    }
    return 0;
}

static int bind_get_gfx0_set(rsx_vk_bind* b, rsx_vk_bind_frame* f,
                             const gfx0_cache_key* key, VkDescriptorSet* out)
{
    const uint64_t h = bind_fnv1a(key, sizeof *key);
    const uint32_t mask = BIND_GFX0_CACHE_CAP - 1u;
    uint32_t empty_slot = UINT32_MAX;

    for (uint32_t p = 0; p < BIND_CACHE_MAX_PROBE; p++) {
        const uint32_t idx = ((uint32_t)h + p) & mask;
        gfx0_cache_slot* s = &f->cache->gfx0[idx];
        if (s->gen != f->cache_gen) {
            empty_slot = idx;
            break;
        }
        if (s->hash == h && memcmp(&s->key, key, sizeof *key) == 0) {
            f->sets_reused++;
            *out = s->set;
            return 0;
        }
    }

    VkDescriptorSetLayout dsl = key->per_unit ? b->dsl_gfx_unit_0 : b->dsl_gfx_array_0;
    if (bind_alloc_set(b, f, dsl, out) != 0)
        return -1;

    VkDescriptorBufferInfo bufs[RSX_VK_GFX_DYN_COUNT];
    for (uint32_t i = 0; i < RSX_VK_GFX_DYN_COUNT; i++) {
        bufs[i].buffer = key->dyn_buf[i];
        bufs[i].offset = 0;
        bufs[i].range  = key->dyn_range[i];
    }
    VkDescriptorImageInfo ps_imgs[RSX_VK_PS_TEX_SLOTS];
    VkDescriptorImageInfo ps_smps[RSX_VK_PS_TEX_SLOTS];
    for (uint32_t i = 0; i < RSX_VK_PS_TEX_SLOTS; i++) {
        ps_imgs[i].sampler = VK_NULL_HANDLE;
        ps_imgs[i].imageView = key->ps_tex[i];
        ps_imgs[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ps_smps[i].sampler = key->ps_smp[i];
        ps_smps[i].imageView = VK_NULL_HANDLE;
        ps_smps[i].imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    VkDescriptorImageInfo vs_imgs[RSX_VK_VS_TEX_SLOTS];
    for (uint32_t i = 0; i < RSX_VK_VS_TEX_SLOTS; i++) {
        vs_imgs[i].sampler = VK_NULL_HANDLE;
        vs_imgs[i].imageView = key->vs_tex[i];
        vs_imgs[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    /* Note: bindings 500..503 use immutable samplers and are not written. */
    static const uint32_t dyn_bindings[RSX_VK_GFX_DYN_COUNT] = {
        RSX_VK_BIND_PS_CB1, RSX_VK_BIND_PS_CB2,
        RSX_VK_BIND_VS_CB0, RSX_VK_BIND_VS_CB3, RSX_VK_BIND_VS_CB4,
        RSX_VK_BIND_VS_RAW_VB, RSX_VK_BIND_VS_RAW_TAB
    };
    static const VkDescriptorType dyn_types[RSX_VK_GFX_DYN_COUNT] = {
        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC
    };

    VkWriteDescriptorSet writes[32];
    uint32_t nw = 0;
    for (uint32_t i = 0; i < RSX_VK_GFX_DYN_COUNT; i++) {
        writes[nw++] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = *out,
            .dstBinding = dyn_bindings[i],
            .descriptorCount = 1,
            .descriptorType = dyn_types[i],
            .pBufferInfo = &bufs[i],
        };
    }
    if (key->per_unit) {
        for (uint32_t i = 0; i < RSX_VK_PS_TEX_SLOTS; i++) {
            writes[nw++] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = *out,
                .dstBinding = RSX_VK_BIND_PS_TEX_BASE + i,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                .pImageInfo = &ps_imgs[i],
            };
        }
    } else {
        writes[nw++] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = *out,
            .dstBinding = RSX_VK_BIND_PS_TEX_BASE,
            .descriptorCount = RSX_VK_PS_TEX_SLOTS,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .pImageInfo = ps_imgs,
        };
    }
    writes[nw++] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = *out,
        .dstBinding = RSX_VK_BIND_PS_SMP_BASE,
        .descriptorCount = RSX_VK_PS_TEX_SLOTS,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
        .pImageInfo = ps_smps,
    };
    for (uint32_t i = 0; i < RSX_VK_VS_TEX_SLOTS; i++) {
        writes[nw++] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = *out,
            .dstBinding = RSX_VK_BIND_VS_TEX_BASE + i,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .pImageInfo = &vs_imgs[i],
        };
    }
    b->vk->fn.vkUpdateDescriptorSets(b->vk->device, nw, writes, 0, NULL);

    if (empty_slot != UINT32_MAX) {
        gfx0_cache_slot* s = &f->cache->gfx0[empty_slot];
        s->gen = f->cache_gen;
        s->hash = h;
        s->key = *key;
        s->set = *out;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Graphics, compute, and push-constant binding
 * -------------------------------------------------------------------------*/

int rsx_vk_bind_graphics(rsx_vk_bind* b, uint32_t frame_idx, VkCommandBuffer cmd,
                         const rsx_vk_gfx_bind* state)
{
    if (!b || !b->vk || !b->vk->device || !cmd || !state || frame_idx >= RSX_VK_FRAMES)
        return -1;

    rsx_vk_bind_frame* f = &b->frames[frame_idx];
    gfx0_cache_key key0;
    memset(&key0, 0, sizeof key0);
    key0.per_unit = state->per_unit ? 1u : 0u;

    /* Resolve 7 dynamic buffer bindings in ascending binding order: b1, b2, b0, b3, b4, t20, t21. */
    const rsx_vk_buf_bind* in_bufs[RSX_VK_GFX_DYN_COUNT] = {
        &state->ps_cb1, &state->ps_cb2,
        &state->vs_cb0, &state->vs_cb3, &state->vs_cb4,
        &state->vs_vb,  &state->vs_tab
    };
    uint32_t dyn_offs[RSX_VK_GFX_DYN_COUNT];
    for (uint32_t i = 0; i < RSX_VK_GFX_DYN_COUNT; i++) {
        if (bind_resolve_buf(b, in_bufs[i], i >= 5u,
                             &key0.dyn_buf[i], &key0.dyn_range[i], &dyn_offs[i]) != 0)
            return -1;
    }

    for (uint32_t i = 0; i < RSX_VK_PS_TEX_SLOTS; i++) {
        key0.ps_smp[i] = state->ps_smp[i] ? state->ps_smp[i] : b->default_sampler;
    }
    for (uint32_t i = 0; i < RSX_VK_VS_TEX_SLOTS; i++) {
        key0.vs_tex[i] = state->vs_tex[i] ? state->vs_tex[i] : bind_empty_view(b, RSX_VK_DIM_2D);
    }

    if (state->per_unit) {
        for (uint32_t i = 0; i < RSX_VK_PS_TEX_SLOTS; i++) {
            const rsx_vk_tex_dim dim = (rsx_vk_tex_dim)state->ps_tex_dim[i];
            key0.ps_tex[i] = state->ps_tex[i] ? state->ps_tex[i] : bind_empty_view(b, dim);
        }
        VkDescriptorSet set0 = VK_NULL_HANDLE;
        if (bind_get_gfx0_set(b, f, &key0, &set0) != 0)
            return -1;
        b->vk->fn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          b->layout_gfx_unit, 0, 1, &set0,
                                          RSX_VK_GFX_DYN_COUNT, dyn_offs);
        return 0;
    }

    /* Array mode: route each pixel unit into Set 0 (2D), Set 1 (Cube), or Set 2 (3D). */
    VkImageView cube_views[RSX_VK_PS_TEX_SLOTS];
    VkImageView vol_views[RSX_VK_PS_TEX_SLOTS];
    const VkImageView empty_2d   = bind_empty_view(b, RSX_VK_DIM_2D);
    const VkImageView empty_cube = bind_empty_view(b, RSX_VK_DIM_CUBE);
    const VkImageView empty_3d   = bind_empty_view(b, RSX_VK_DIM_3D);
    for (uint32_t i = 0; i < RSX_VK_PS_TEX_SLOTS; i++) {
        key0.ps_tex[i] = empty_2d;
        cube_views[i]  = empty_cube;
        vol_views[i]   = empty_3d;
        if (state->ps_tex[i]) {
            if (state->ps_tex_dim[i] == RSX_VK_DIM_CUBE)      cube_views[i]  = state->ps_tex[i];
            else if (state->ps_tex_dim[i] == RSX_VK_DIM_3D)   vol_views[i]   = state->ps_tex[i];
            else                                              key0.ps_tex[i] = state->ps_tex[i];
        }
    }

    VkDescriptorSet sets[3] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    if (bind_get_gfx0_set(b, f, &key0, &sets[0]) != 0 ||
        bind_get_tex_array_set(b, f, f->cache->cube,  cube_views, &sets[1]) != 0 ||
        bind_get_tex_array_set(b, f, f->cache->tex3d, vol_views,  &sets[2]) != 0)
        return -1;

    b->vk->fn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                      b->layout_gfx_array, 0, 3, sets,
                                      RSX_VK_GFX_DYN_COUNT, dyn_offs);
    return 0;
}

int rsx_vk_bind_compute_img(rsx_vk_bind* b, uint32_t frame_idx, VkCommandBuffer cmd,
                            const rsx_vk_cs_img_bind* state)
{
    if (!b || !b->vk || !b->vk->device || !cmd || !state || frame_idx >= RSX_VK_FRAMES)
        return -1;

    VkBuffer cb_buf = VK_NULL_HANDLE;
    VkDeviceSize cb_range = 0;
    uint32_t cb_off = 0;
    if (bind_resolve_buf(b, &state->cb0, 0, &cb_buf, &cb_range, &cb_off) != 0)
        return -1;

    VkDescriptorSet set = VK_NULL_HANDLE;
    if (bind_alloc_set(b, &b->frames[frame_idx], b->dsl_cs_img, &set) != 0)
        return -1;

    VkDescriptorBufferInfo bi = { cb_buf, 0, cb_range };
    VkDescriptorImageInfo srv = { VK_NULL_HANDLE, state->src_tex ? state->src_tex : bind_empty_view(b, RSX_VK_DIM_2D), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo smp = { state->smp0 ? state->smp0 : b->default_sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    VkDescriptorImageInfo uav = { VK_NULL_HANDLE, state->dst_img, VK_IMAGE_LAYOUT_GENERAL };

    VkWriteDescriptorSet writes[4];
    uint32_t nw = 0;
    writes[nw++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = RSX_VK_BIND_CS_CB0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi };
    writes[nw++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = RSX_VK_BIND_CS_T0,  .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,          .pImageInfo  = &srv };
    writes[nw++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = RSX_VK_BIND_CS_S0,  .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,                .pImageInfo  = &smp };
    if (state->dst_img || b->vk->has_null_descriptor) {
        writes[nw++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = RSX_VK_BIND_CS_U0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &uav };
    }
    b->vk->fn.vkUpdateDescriptorSets(b->vk->device, nw, writes, 0, NULL);
    b->vk->fn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                      b->layout_cs_img, 0, 1, &set,
                                      RSX_VK_CS_IMG_DYN_COUNT, &cb_off);
    return 0;
}

int rsx_vk_bind_compute_buf(rsx_vk_bind* b, uint32_t frame_idx, VkCommandBuffer cmd,
                            const rsx_vk_cs_buf_bind* state)
{
    if (!b || !b->vk || !b->vk->device || !cmd || !state || frame_idx >= RSX_VK_FRAMES)
        return -1;

    const rsx_vk_buf_bind* in_bufs[RSX_VK_CS_BUF_DYN_COUNT] = {
        &state->cb0, &state->srv0, &state->srv1, &state->uav0
    };
    VkDescriptorBufferInfo bi[RSX_VK_CS_BUF_DYN_COUNT];
    uint32_t dyn_offs[RSX_VK_CS_BUF_DYN_COUNT];
    for (uint32_t i = 0; i < RSX_VK_CS_BUF_DYN_COUNT; i++) {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceSize range = 0;
        if (bind_resolve_buf(b, in_bufs[i], i >= 1u, &buf, &range, &dyn_offs[i]) != 0)
            return -1;
        bi[i].buffer = buf;
        bi[i].offset = 0;
        bi[i].range  = range;
    }

    VkDescriptorSet set = VK_NULL_HANDLE;
    if (bind_alloc_set(b, &b->frames[frame_idx], b->dsl_cs_buf, &set) != 0)
        return -1;

    static const uint32_t cs_bindings[RSX_VK_CS_BUF_DYN_COUNT] = {
        RSX_VK_BIND_CS_CB0, RSX_VK_BIND_CS_T0, RSX_VK_BIND_CS_T1, RSX_VK_BIND_CS_U0
    };
    static const VkDescriptorType cs_types[RSX_VK_CS_BUF_DYN_COUNT] = {
        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC
    };
    VkWriteDescriptorSet writes[RSX_VK_CS_BUF_DYN_COUNT];
    for (uint32_t i = 0; i < RSX_VK_CS_BUF_DYN_COUNT; i++) {
        writes[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = set,
            .dstBinding = cs_bindings[i],
            .descriptorCount = 1,
            .descriptorType = cs_types[i],
            .pBufferInfo = &bi[i],
        };
    }
    b->vk->fn.vkUpdateDescriptorSets(b->vk->device, RSX_VK_CS_BUF_DYN_COUNT, writes, 0, NULL);
    b->vk->fn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                      b->layout_cs_buf, 0, 1, &set,
                                      RSX_VK_CS_BUF_DYN_COUNT, dyn_offs);
    return 0;
}

int rsx_vk_bind_push_graphics(const rsx_vk_bind* b, VkCommandBuffer cmd, int per_unit,
                              uint32_t offset, uint32_t size, const void* data)
{
    if (!b || !b->vk || !cmd || !data || size == 0 || (offset & 3u) || (size & 3u))
        return -1;
    if (offset > b->gfx_push_size || size > b->gfx_push_size - offset) {
        VK_LOG("bind: graphics push constants [%u, +%u) exceed limit %u\n",
               offset, size, b->gfx_push_size);
        return -1;
    }
    VkPipelineLayout pl = per_unit ? b->layout_gfx_unit : b->layout_gfx_array;
    b->vk->fn.vkCmdPushConstants(cmd, pl,
                                 VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                 offset, size, data);
    return 0;
}

int rsx_vk_bind_push_compute(const rsx_vk_bind* b, VkCommandBuffer cmd, int is_buf_layout,
                             uint32_t offset, uint32_t size, const void* data)
{
    if (!b || !b->vk || !cmd || !data || size == 0 || (offset & 3u) || (size & 3u))
        return -1;
    const uint32_t limit = is_buf_layout ? b->cs_buf_push_size : b->cs_img_push_size;
    if (offset > limit || size > limit - offset) {
        VK_LOG("bind: compute push constants [%u, +%u) exceed limit %u\n", offset, size, limit);
        return -1;
    }
    VkPipelineLayout pl = is_buf_layout ? b->layout_cs_buf : b->layout_cs_img;
    b->vk->fn.vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, offset, size, data);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Startup validation self-test
 * -------------------------------------------------------------------------*/

int rsx_vk_bind_test(rsx_vk_bind* b)
{
    if (!b || !b->vk || !b->mem)
        return -1;
    rsx_vk_device* vk = b->vk;
    rsx_vk_memory* m = b->mem;
    const LONG v_before = vk->validation_errors;

    rsx_vk_image img_2d = {0}, img_cube = {0}, img_3d = {0}, img_ds = {0}, img_stor = {0};
    rsx_vk_buffer dyn_buf = {0};
    VkImageView v_2d = VK_NULL_HANDLE, v_2d_swz = VK_NULL_HANDLE, v_rtv = VK_NULL_HANDLE;
    VkImageView v_cube = VK_NULL_HANDLE, v_3d = VK_NULL_HANDLE;
    VkImageView v_depth = VK_NULL_HANDLE, v_stencil = VK_NULL_HANDLE, v_dsv = VK_NULL_HANDLE;
    VkImageView v_uav = VK_NULL_HANDLE;
    int ok = 1;
    uint32_t reuse_checked = 0;

    /* 1. Create test images covering 2D, Cube, 3D, Depth/Stencil, and Storage. */
    const rsx_vk_image_desc d2d   = { DXGI_FORMAT_R8G8B8A8_UNORM,    VK_IMAGE_TYPE_2D, 8, 8, 1, 2, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0 };
    const rsx_vk_image_desc dcube = { DXGI_FORMAT_R8G8B8A8_UNORM,    VK_IMAGE_TYPE_2D, 4, 4, 1, 1, 6, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT };
    const rsx_vk_image_desc d3d   = { DXGI_FORMAT_R8G8B8A8_UNORM,    VK_IMAGE_TYPE_3D, 4, 4, 4, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0 };
    const rsx_vk_image_desc dds   = { DXGI_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_TYPE_2D, 8, 8, 1, 1, 1, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0 };
    const rsx_vk_image_desc dstor = { DXGI_FORMAT_R8G8B8A8_UNORM,    VK_IMAGE_TYPE_2D, 8, 8, 1, 1, 1, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0 };
    if (rsx_vk_image_make(m, &d2d, &img_2d) != 0 || rsx_vk_image_make(m, &dcube, &img_cube) != 0 ||
        rsx_vk_image_make(m, &d3d, &img_3d) != 0 || rsx_vk_image_make(m, &dds,   &img_ds)   != 0 ||
        rsx_vk_image_make(m, &dstor, &img_stor) != 0 ||
        rsx_vk_buffer_make(m, 65536u, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, RSX_VK_MEM_DEVICE, &dyn_buf) != 0) {
        ok = 0; goto cleanup;
    }

    /* 2. Create and validate every view kind (including depth-only, stencil-only, swizzled, RTV/DSV/UAV). */
    const rsx_vk_view_desc vd_2d      = { DXGI_FORMAT_UNKNOWN,            VK_IMAGE_VIEW_TYPE_2D,   RSX_VK_VIEW_SAMPLED, 0, 0, 0, 0, 0, 0, 0 };
    const rsx_vk_view_desc vd_2d_swz  = { DXGI_FORMAT_UNKNOWN,            VK_IMAGE_VIEW_TYPE_2D,   RSX_VK_VIEW_SAMPLED, 0, 0, 1, 0, 1, (0u | (0u << 3) | (0u << 6) | (5u << 9)), 1 };
    const rsx_vk_view_desc vd_rtv     = { DXGI_FORMAT_UNKNOWN,            VK_IMAGE_VIEW_TYPE_2D,   RSX_VK_VIEW_RTV,     0, 0, 1, 0, 1, (2u | (1u << 3) | (0u << 6) | (5u << 9)), 1 };
    const rsx_vk_view_desc vd_cube    = { DXGI_FORMAT_UNKNOWN,            VK_IMAGE_VIEW_TYPE_CUBE, RSX_VK_VIEW_SAMPLED, 0, 0, 1, 0, 6, 0, 0 };
    const rsx_vk_view_desc vd_3d      = { DXGI_FORMAT_UNKNOWN,            VK_IMAGE_VIEW_TYPE_3D,   RSX_VK_VIEW_SAMPLED, 0, 0, 1, 0, 1, 0, 0 };
    const rsx_vk_view_desc vd_depth   = { DXGI_FORMAT_R24_UNORM_X8_TYPELESS,  VK_IMAGE_VIEW_TYPE_2D, RSX_VK_VIEW_SAMPLED, 0, 0, 1, 0, 1, 0, 0 };
    const rsx_vk_view_desc vd_stencil = { DXGI_FORMAT_X24_TYPELESS_G8_UINT,   VK_IMAGE_VIEW_TYPE_2D, RSX_VK_VIEW_SAMPLED, 0, 0, 1, 0, 1, 0, 0 };
    const rsx_vk_view_desc vd_dsv     = { DXGI_FORMAT_D24_UNORM_S8_UINT,      VK_IMAGE_VIEW_TYPE_2D, RSX_VK_VIEW_DSV,     0, 0, 1, 0, 1, 0, 0 };
    const rsx_vk_view_desc vd_uav     = { DXGI_FORMAT_UNKNOWN,            VK_IMAGE_VIEW_TYPE_2D,   RSX_VK_VIEW_STORAGE, 0, 0, 1, 0, 1, 0, 0 };
    if (rsx_vk_view_make(m, &img_2d,   &vd_2d,      &v_2d)      != 0 ||
        rsx_vk_view_make(m, &img_2d,   &vd_2d_swz,  &v_2d_swz)  != 0 ||
        rsx_vk_view_make(m, &img_2d,   &vd_rtv,     &v_rtv)     != 0 ||
        rsx_vk_view_make(m, &img_cube, &vd_cube,    &v_cube)    != 0 ||
        rsx_vk_view_make(m, &img_3d,   &vd_3d,      &v_3d)      != 0 ||
        rsx_vk_view_make(m, &img_ds,   &vd_depth,   &v_depth)   != 0 ||
        rsx_vk_view_make(m, &img_ds,   &vd_stencil, &v_stencil) != 0 ||
        rsx_vk_view_make(m, &img_ds,   &vd_dsv,     &v_dsv)     != 0 ||
        rsx_vk_view_make(m, &img_stor, &vd_uav,     &v_uav)     != 0) {
        ok = 0;
        goto cleanup;
    }

    /* 3. Test samplers: standard, anisotropic, mirror-clamp, custom border + deduplication. */
    const rsx_vk_sampler_desc sd_aniso = {
        .min_filter = 1, .mag_filter = 1, .mip_filter = 1,
        .wrap_u = 1, .wrap_v = 2, .wrap_w = 6,
        .max_aniso = 16, .mip_lod_bias = -0.5f, .min_lod = 0.0f, .max_lod = VK_LOD_CLAMP_NONE,
    };
    const rsx_vk_sampler_desc sd_border_std = {
        .min_filter = 0, .mag_filter = 0, .mip_filter = 0,
        .wrap_u = 4, .wrap_v = 4, .wrap_w = 3,
        .max_aniso = 1, .min_lod = 0.0f, .max_lod = 0.0f,
        .border_color = { 1.0f, 1.0f, 1.0f, 1.0f },
    };
    const rsx_vk_sampler_desc sd_border_custom = {
        .min_filter = 1, .mag_filter = 1, .mip_filter = 0,
        .wrap_u = 4, .wrap_v = 4, .wrap_w = 4,
        .max_aniso = 1, .min_lod = 0.0f, .max_lod = 8.0f,
        .border_color = { 0.25f, 0.5f, 0.75f, 1.0f },
    };
    const uint32_t smp_before = b->sampler_count;
    VkSampler s_aniso  = rsx_vk_sampler_get(b, &sd_aniso);
    VkSampler s_aniso2 = rsx_vk_sampler_get(b, &sd_aniso);
    VkSampler s_bstd   = rsx_vk_sampler_get(b, &sd_border_std);
    VkSampler s_bcust  = rsx_vk_sampler_get(b, &sd_border_custom);
    VkSampler s_bcust2 = rsx_vk_sampler_get(b, &sd_border_custom);
    if (!s_aniso || s_aniso != s_aniso2 || !s_bstd || !s_bcust || s_bcust != s_bcust2 ||
        b->sampler_count != smp_before + 3u) {
        VK_LOG("bind test: sampler creation or deduplication check failed\n");
        ok = 0;
        goto cleanup;
    }

    /* 4. Multi-frame bind, reuse, submit/wait, and pool reset cycle (0 -> 1 -> 0). */
    const VkDeviceSize ubo_step  = bind_align_up(1024u, rsx_vk_bind_ubo_align(b));
    const VkDeviceSize ssbo_step = bind_align_up(1024u, rsx_vk_bind_ssbo_align(b));
    uint32_t pc_words[40];
    for (uint32_t i = 0; i < 40u; i++) pc_words[i] = 0x12340000u + i;

    for (uint32_t pass = 0; pass < 3u; pass++) {
        const uint32_t fi = pass % RSX_VK_FRAMES;
        if (rsx_vk_bind_begin_frame(b, fi) != 0) {
            ok = 0;
            goto cleanup;
        }
        rsx_vk_oneshot os = {0};
        if (rsx_vk_oneshot_begin(vk, &os) != 0) {
            ok = 0;
            goto cleanup;
        }
        if (pass == 0) {
            rsx_vk_cmd_image_layout(vk, os.cmd, &img_2d,   NULL, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            rsx_vk_cmd_image_layout(vk, os.cmd, &img_cube, NULL, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            rsx_vk_cmd_image_layout(vk, os.cmd, &img_3d,   NULL, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            rsx_vk_cmd_image_layout(vk, os.cmd, &img_ds,   NULL, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            rsx_vk_cmd_image_layout(vk, os.cmd, &img_stor, NULL, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        }

        /* 4a. Array-mode graphics draw with mixed 2D/Cube/3D/depth/stencil + empty slots. */
        int pass_ok = 1;
        rsx_vk_gfx_bind gb;
        memset(&gb, 0, sizeof gb);
        gb.ps_tex[0] = v_2d;      gb.ps_tex_dim[0] = RSX_VK_DIM_2D;
        gb.ps_tex[1] = v_cube;    gb.ps_tex_dim[1] = RSX_VK_DIM_CUBE;
        gb.ps_tex[2] = v_3d;      gb.ps_tex_dim[2] = RSX_VK_DIM_3D;
        gb.ps_tex[3] = v_depth;   gb.ps_tex_dim[3] = RSX_VK_DIM_2D;
        gb.ps_tex[4] = v_stencil; gb.ps_tex_dim[4] = RSX_VK_DIM_2D;
        gb.ps_tex[5] = v_2d_swz;  gb.ps_tex_dim[5] = RSX_VK_DIM_2D;
        /* Units 6..15 NULL (empty slots), samplers 3..15 NULL (default sampler). */
        gb.ps_smp[0] = s_aniso; gb.ps_smp[1] = s_bstd; gb.ps_smp[2] = s_bcust;
        gb.vs_tex[0] = v_2d;
        gb.ps_cb1 = (rsx_vk_buf_bind){ dyn_buf.handle, 0,              1024u };
        gb.ps_cb2 = (rsx_vk_buf_bind){ dyn_buf.handle, ubo_step,       1024u };
        gb.vs_cb0 = (rsx_vk_buf_bind){ dyn_buf.handle, ubo_step * 2u,  4096u };
        gb.vs_cb3 = (rsx_vk_buf_bind){ VK_NULL_HANDLE, 0,              0u }; /* dummy fallback */
        gb.vs_cb4 = (rsx_vk_buf_bind){ dyn_buf.handle, ubo_step * 6u,  256u };
        gb.vs_vb  = (rsx_vk_buf_bind){ dyn_buf.handle, ssbo_step,      2048u };
        gb.vs_tab = (rsx_vk_buf_bind){ dyn_buf.handle, ssbo_step * 3u, 2048u };

        if (rsx_vk_bind_graphics(b, fi, os.cmd, &gb) != 0)
            pass_ok = 0;

        /* 4b. Second draw changing only dynamic buffer offsets: must reuse Sets 0, 1, 2. */
        if (pass_ok) {
            const uint32_t alloc_before = b->frames[fi].sets_allocated;
            const uint32_t reuse_before = b->frames[fi].sets_reused;
            gb.ps_cb1.offset = ubo_step;
            gb.vs_cb0.offset = ubo_step * 3u;
            gb.vs_vb.offset  = ssbo_step * 2u;
            if (rsx_vk_bind_graphics(b, fi, os.cmd, &gb) != 0) {
                pass_ok = 0;
            } else if (b->frames[fi].sets_allocated != alloc_before ||
                       b->frames[fi].sets_reused != reuse_before + 3u) {
                VK_LOG("bind test: descriptor reuse mismatch (alloc %u->%u, reuse %u->%u)\n",
                       alloc_before, b->frames[fi].sets_allocated,
                       reuse_before, b->frames[fi].sets_reused);
                pass_ok = 0;
            } else {
                reuse_checked += 3u;
            }
        }
        if (pass_ok && b->gfx_push_size > 0 &&
            rsx_vk_bind_push_graphics(b, os.cmd, 0, 0, b->gfx_push_size, pc_words) != 0)
            pass_ok = 0;

        /* 4c. Per-unit graphics mode with mixed 2D/Cube/3D and empty slots. */
        gb.per_unit = 1;
        if (pass_ok && (rsx_vk_bind_graphics(b, fi, os.cmd, &gb) != 0 ||
            (b->gfx_push_size > 0 &&
             rsx_vk_bind_push_graphics(b, os.cmd, 1, 0, b->gfx_push_size, pc_words) != 0)))
            pass_ok = 0;

        /* 4d. Compute image and compute buffer bindings + push constants. */
        const rsx_vk_cs_img_bind cib = {
            .cb0 = { dyn_buf.handle, ubo_step, 256u },
            .src_tex = v_depth, .smp0 = s_bstd, .dst_img = v_uav,
        };
        const rsx_vk_cs_buf_bind cbb = {
            .cb0  = { dyn_buf.handle, ubo_step,       256u },
            .srv0 = { dyn_buf.handle, ssbo_step,      2048u },
            .srv1 = { dyn_buf.handle, ssbo_step * 3u, 2048u },
            .uav0 = { dyn_buf.handle, ssbo_step * 5u, 2048u },
        };
        if (pass_ok && (rsx_vk_bind_compute_img(b, fi, os.cmd, &cib) != 0 ||
            (b->cs_img_push_size >= 16u &&
             rsx_vk_bind_push_compute(b, os.cmd, 0, 0, 16u, pc_words) != 0) ||
            rsx_vk_bind_compute_buf(b, fi, os.cmd, &cbb) != 0 ||
            (b->cs_buf_push_size > 0 &&
             rsx_vk_bind_push_compute(b, os.cmd, 1, 0, b->cs_buf_push_size, pc_words) != 0)))
            pass_ok = 0;

        if (rsx_vk_oneshot_finish(vk, &os) != 0 || !pass_ok) {
            ok = 0;
            goto cleanup;
        }
    }

    /* Reset frame pools cleanly after the test so the renderer starts fresh. */
    for (uint32_t fi = 0; fi < RSX_VK_FRAMES; fi++) {
        if (rsx_vk_bind_begin_frame(b, fi) != 0) { ok = 0; goto cleanup; }
    }

cleanup:
    rsx_vk_view_free(vk, &v_2d);      rsx_vk_view_free(vk, &v_2d_swz); rsx_vk_view_free(vk, &v_rtv);
    rsx_vk_view_free(vk, &v_cube);    rsx_vk_view_free(vk, &v_3d);     rsx_vk_view_free(vk, &v_depth);
    rsx_vk_view_free(vk, &v_stencil); rsx_vk_view_free(vk, &v_dsv);    rsx_vk_view_free(vk, &v_uav);
    rsx_vk_image_free(m, &img_2d);    rsx_vk_image_free(m, &img_cube); rsx_vk_image_free(m, &img_3d);
    rsx_vk_image_free(m, &img_ds);    rsx_vk_image_free(m, &img_stor); rsx_vk_buffer_free(m, &dyn_buf);

    const LONG v_errs = vk->validation_errors - v_before;
    if (!ok || v_errs != 0) {
        VK_LOG("bind test: FAILED on %s (ok=%d, validation_errors=%ld)\n",
               vk->props.deviceName, ok, (long)v_errs);
        fflush(stderr);
        return -1;
    }
    VK_LOG("bind test: PASSED on %s (null_desc=%d, custom_border=%d/%u, mirror_clamp=%d, aniso=%d, gfx_push=%u, reused=%u, validation_errors=0)\n",
           vk->props.deviceName, vk->has_null_descriptor,
           vk->has_custom_border_color, b->custom_border_count,
           vk->has_mirror_clamp_to_edge, vk->has_anisotropy,
           b->gfx_push_size, reuse_checked);
    fflush(stderr);
    return 0;
}
