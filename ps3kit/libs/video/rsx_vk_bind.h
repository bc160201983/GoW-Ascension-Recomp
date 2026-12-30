/*
 * ps3recomp - Windows live renderer on Vulkan: descriptor layouts, per-frame
 * descriptor pools, image views, samplers, and constant/buffer bindings.
 *
 * Binding numbers match DXC's SPIR-V shifts in rsx_vk_shader.c:
 *   Pixel  (ps_6_0): b+0,   t+100, s+200  (spaces 0, 1, 2 -> sets 0, 1, 2)
 *   Vertex (vs_6_0): b+300, t+400, s+500  (space 0 -> set 0)
 *   Compute(cs_6_0): b+0,   t+100, s+200, u+300
 *
 * Two graphics descriptor-set-0 layouts are supported:
 *   - Array mode:    Set 0 has Texture2D[16] at binding 100, Set 1 has
 *                    TextureCube[16] at binding 100, Set 2 has Texture3D[16]
 *                    at binding 100 (FPDYN, UBER, and 2D-only specialized PS).
 *   - Per-unit mode: Set 0 has individual bindings 100..115 (count 1 each)
 *                    for specialized shaders with Cube or 3D units.
 */
#ifndef PS3RECOMP_RSX_VK_BIND_H
#define PS3RECOMP_RSX_VK_BIND_H

#include "rsx_vk_memory.h"
#include "rsx_vk_swapchain.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RSX_VK_PS_TEX_SLOTS      16u
#define RSX_VK_VS_TEX_SLOTS       4u
#define RSX_VK_GFX_DYN_COUNT      7u
#define RSX_VK_CS_IMG_DYN_COUNT   1u
#define RSX_VK_CS_BUF_DYN_COUNT   4u

/* Graphics Set 0 binding numbers (matches rsx_vk_shader.c shifts). */
#define RSX_VK_BIND_PS_CB1        1u
#define RSX_VK_BIND_PS_CB2        2u
#define RSX_VK_BIND_PS_TEX_BASE 100u
#define RSX_VK_BIND_PS_SMP_BASE 200u
#define RSX_VK_BIND_VS_CB0      300u
#define RSX_VK_BIND_VS_CB3      303u
#define RSX_VK_BIND_VS_CB4      304u
#define RSX_VK_BIND_VS_TEX_BASE 416u
#define RSX_VK_BIND_VS_RAW_VB   420u
#define RSX_VK_BIND_VS_RAW_TAB  421u
#define RSX_VK_BIND_VS_SMP_BASE 500u

/* Compute Set 0 binding numbers. */
#define RSX_VK_BIND_CS_CB0        0u
#define RSX_VK_BIND_CS_T0       100u
#define RSX_VK_BIND_CS_T1       101u
#define RSX_VK_BIND_CS_S0       200u
#define RSX_VK_BIND_CS_U0       300u

#define RSX_VK_MAX_SAMPLERS     2048u
#define RSX_VK_BIND_MAX_POOLS     16u

typedef enum rsx_vk_tex_dim {
    RSX_VK_DIM_2D = 0,
    RSX_VK_DIM_CUBE = 1,
    RSX_VK_DIM_3D = 2,
} rsx_vk_tex_dim;

typedef enum rsx_vk_view_use {
    RSX_VK_VIEW_SAMPLED = 0,
    RSX_VK_VIEW_RTV,
    RSX_VK_VIEW_DSV,
    RSX_VK_VIEW_STORAGE,
} rsx_vk_view_use;

typedef struct rsx_vk_view_desc {
    DXGI_FORMAT        format;      /* DXGI_FORMAT_UNKNOWN -> image's own format */
    VkImageViewType    type;
    rsx_vk_view_use    use;
    VkImageAspectFlags aspect;      /* 0 -> auto from format and use */
    uint32_t           base_mip;
    uint32_t           mip_count;   /* 0 -> all remaining mips */
    uint32_t           base_layer;
    uint32_t           layer_count; /* 0 -> remaining layers (6 for CUBE, 1 for 3D) */
    uint32_t           shader4;     /* D3D12 Shader4ComponentMapping (sampled only) */
    int                has_shader4;
} rsx_vk_view_desc;

typedef struct rsx_vk_sampler_desc {
    uint8_t min_filter;      /* 0 = nearest, 1 = linear */
    uint8_t mag_filter;      /* 0 = nearest, 1 = linear */
    uint8_t mip_filter;      /* 0 = nearest, 1 = linear */
    uint8_t wrap_u;          /* RSX GCM wrap mode (1..8) */
    uint8_t wrap_v;
    uint8_t wrap_w;
    uint8_t max_aniso;       /* 1..16 (<= 1 disables anisotropy) */
    uint8_t compare_enable;
    uint8_t compare_op;      /* VkCompareOp when compare_enable != 0 */
    float   mip_lod_bias;
    float   min_lod;
    float   max_lod;
    float   border_color[4]; /* R, G, B, A in [0, 1] */
} rsx_vk_sampler_desc;

typedef struct rsx_vk_buf_bind {
    VkBuffer     buffer;     /* VK_NULL_HANDLE -> dummy zeroed buffer */
    VkDeviceSize offset;     /* dynamic offset; must satisfy UBO/SSBO alignment */
    VkDeviceSize range;      /* slice size in bytes (0 with NULL buffer -> dummy) */
} rsx_vk_buf_bind;

typedef struct rsx_vk_gfx_bind {
    int             per_unit;                          /* 0 = array Sets 0/1/2, 1 = per-unit Set 0 */
    VkImageView     ps_tex[RSX_VK_PS_TEX_SLOTS];       /* VK_NULL_HANDLE -> empty slot */
    uint8_t         ps_tex_dim[RSX_VK_PS_TEX_SLOTS];   /* rsx_vk_tex_dim per unit */
    VkSampler       ps_smp[RSX_VK_PS_TEX_SLOTS];       /* VK_NULL_HANDLE -> default sampler */
    VkImageView     vs_tex[RSX_VK_VS_TEX_SLOTS];       /* VK_NULL_HANDLE -> empty slot */
    /* Dynamic constant and raw-storage bindings. */
    rsx_vk_buf_bind ps_cb1;   /* b1: PSConstants */
    rsx_vk_buf_bind ps_cb2;   /* b2: FPDYN/UBER table */
    rsx_vk_buf_bind vs_cb0;   /* b0: VPConst */
    rsx_vk_buf_bind vs_cb3;   /* b3: UBER3 VS table */
    rsx_vk_buf_bind vs_cb4;   /* b4: GPConst (144 B) */
    rsx_vk_buf_bind vs_vb;    /* t20: GP_PULL raw VB */
    rsx_vk_buf_bind vs_tab;   /* t21: GP_PULL quotient table */
} rsx_vk_gfx_bind;

typedef struct rsx_vk_cs_img_bind {
    rsx_vk_buf_bind cb0;      /* b0 */
    VkImageView     src_tex;  /* t0 (SHADER_READ_ONLY_OPTIMAL) */
    VkSampler       smp0;     /* s0 (VK_NULL_HANDLE -> default sampler) */
    VkImageView     dst_img;  /* u0 (GENERAL) */
} rsx_vk_cs_img_bind;

typedef struct rsx_vk_cs_buf_bind {
    rsx_vk_buf_bind cb0;      /* b0 */
    rsx_vk_buf_bind srv0;     /* t0 */
    rsx_vk_buf_bind srv1;     /* t1 */
    rsx_vk_buf_bind uav0;     /* u0 */
} rsx_vk_cs_buf_bind;

typedef struct rsx_vk_sampler_cache rsx_vk_sampler_cache;
typedef struct rsx_vk_frame_cache   rsx_vk_frame_cache;

typedef struct rsx_vk_bind_frame {
    VkDescriptorPool    pools[RSX_VK_BIND_MAX_POOLS];
    uint32_t            pool_count;
    uint32_t            active_pool;
    uint32_t            cache_gen;
    rsx_vk_frame_cache* cache;
    uint32_t            sets_allocated;
    uint32_t            sets_reused;
} rsx_vk_bind_frame;

typedef struct rsx_vk_bind {
    rsx_vk_device*        vk;
    rsx_vk_memory*        mem;

    VkDescriptorSetLayout dsl_gfx_array_0;
    VkDescriptorSetLayout dsl_gfx_unit_0;
    VkDescriptorSetLayout dsl_ps_tex_array;   /* shared by Set 1 (Cube) and Set 2 (3D) */
    VkDescriptorSetLayout dsl_cs_img;
    VkDescriptorSetLayout dsl_cs_buf;

    VkPipelineLayout      layout_gfx_array;
    VkPipelineLayout      layout_gfx_unit;
    VkPipelineLayout      layout_cs_img;
    VkPipelineLayout      layout_cs_buf;

    uint32_t              gfx_push_size;
    uint32_t              cs_img_push_size;
    uint32_t              cs_buf_push_size;

    rsx_vk_image          dummy_img_2d;
    rsx_vk_image          dummy_img_cube;
    rsx_vk_image          dummy_img_3d;
    VkImageView           dummy_view_2d;
    VkImageView           dummy_view_cube;
    VkImageView           dummy_view_3d;
    rsx_vk_buffer         dummy_buf;

    VkSampler             default_sampler;    /* linear/clamp */
    VkSampler             vs_sampler;         /* point/clamp immutable vertex sampler */

    SRWLOCK               sampler_lock;
    rsx_vk_sampler_cache* samplers;
    uint32_t              sampler_count;
    uint32_t              custom_border_count;
    int                   sampler_full_logged;
    int                   custom_border_full_logged;

    rsx_vk_bind_frame     frames[RSX_VK_FRAMES];
    uint32_t              current_frame;
} rsx_vk_bind;

/* Initializes layouts, dummy resources, sampler cache, and per-frame pools. */
int  rsx_vk_bind_init(rsx_vk_bind* b, rsx_vk_memory* mem);

/* Waits for device idle and frees every Vulkan object owned by b. Safe on zeroed b. */
void rsx_vk_bind_shutdown(rsx_vk_bind* b);

/* Resets frame_idx's descriptor pools and within-frame reuse cache.
 * The caller must ensure frame_idx's GPU fence has already completed. */
int  rsx_vk_bind_begin_frame(rsx_vk_bind* b, uint32_t frame_idx);

/* Creates / destroys an image view with aspect and swizzle rules enforced. */
int  rsx_vk_view_make(rsx_vk_memory* mem, const rsx_vk_image* img,
                      const rsx_vk_view_desc* d, VkImageView* out);
void rsx_vk_view_free(rsx_vk_device* vk, VkImageView* view);

/* Returns a cached VkSampler matching d (thread safe). VK_NULL_HANDLE on fatal error. */
VkSampler   rsx_vk_sampler_get(rsx_vk_bind* b, const rsx_vk_sampler_desc* d);

/* Returns the 1x1 white fallback view for dim (for explicit SRV_WHITE slots). */
VkImageView rsx_vk_bind_dummy_view(const rsx_vk_bind* b, rsx_vk_tex_dim dim);

/* Alignment helpers for dynamic UBO and SSBO offsets. */
VkDeviceSize rsx_vk_bind_ubo_align(const rsx_vk_bind* b);
VkDeviceSize rsx_vk_bind_ssbo_align(const rsx_vk_bind* b);

/* Allocates or reuses descriptor sets from frame_idx and binds them on cmd. */
int  rsx_vk_bind_graphics(rsx_vk_bind* b, uint32_t frame_idx, VkCommandBuffer cmd,
                          const rsx_vk_gfx_bind* state);
int  rsx_vk_bind_compute_img(rsx_vk_bind* b, uint32_t frame_idx, VkCommandBuffer cmd,
                             const rsx_vk_cs_img_bind* state);
int  rsx_vk_bind_compute_buf(rsx_vk_bind* b, uint32_t frame_idx, VkCommandBuffer cmd,
                             const rsx_vk_cs_buf_bind* state);

/* Pushes inline constants within the layout's configured push-constant range. */
int  rsx_vk_bind_push_graphics(const rsx_vk_bind* b, VkCommandBuffer cmd, int per_unit,
                               uint32_t offset, uint32_t size, const void* data);
int  rsx_vk_bind_push_compute(const rsx_vk_bind* b, VkCommandBuffer cmd, int is_buf_layout,
                              uint32_t offset, uint32_t size, const void* data);

/* Startup validation self-test (run when validation is enabled). Returns 0 on pass. */
int  rsx_vk_bind_test(rsx_vk_bind* b);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_VK_BIND_H */
