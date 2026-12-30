/*
 * ps3recomp - Windows live renderer on Vulkan: graphics and compute pipelines,
 * the pipeline cache and dynamic rendering.
 *
 * A graphics pipeline is described with the renderer's own D3D12 description,
 * so both renderers get their render state from the same code. The shader
 * bytecode in it is SPIR-V from DXC (rsx_vk_shader.c).
 *
 * Pipeline layouts:
 *   RSX_VK_PL_GAME   rsx_vk_bind's graphics layouts, array or per-unit by what
 *                    the pixel shader declares
 *   RSX_VK_PL_PP     the renderer's full-screen passes: b0 (both stages), t0-t3,
 *                    samplers s0 point and s1 linear
 *   RSX_VK_PL_CS_*   rsx_vk_bind's compute layouts
 *
 * No shader uses push constants: DirectX root constants (GPConst, 144 B) are a
 * dynamic uniform buffer, so a card with only 128 B (Radeon 780M) works.
 */
#ifndef PS3RECOMP_RSX_VK_PIPELINE_H
#define PS3RECOMP_RSX_VK_PIPELINE_H

#include "rsx_vk_bind.h"
#include "rsx_vk_live.h"

#include <d3d12.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RSX_VK_BIND_PP_PS_CB 0u
#define RSX_VK_MAX_STAGE_IO 32u

typedef enum rsx_vk_layout_kind {
    RSX_VK_PL_GAME = 0,
    RSX_VK_PL_PP,
    RSX_VK_PL_CS_IMG,
    RSX_VK_PL_CS_BUF,
    RSX_VK_PL_GIVEN,     /* the caller's layout */
} rsx_vk_layout_kind;

typedef struct rsx_vk_stage_var {
    char     semantic[24];
    uint32_t location;
    uint32_t is_uint;
} rsx_vk_stage_var;

#define RSX_VK_MAX_RESOURCES 96u

/* One bound variable of a module. */
typedef struct rsx_vk_resource {
    uint32_t         set, binding, count;
    uint32_t         dim;                 /* rsx_vk_tex_dim of images */
    VkDescriptorType type;
} rsx_vk_resource;

/* What a SPIR-V module from DXC declares. */
typedef struct rsx_vk_reflect {
    rsx_vk_resource  res[RSX_VK_MAX_RESOURCES];
    uint32_t         n_res;
    int              unsupported;         /* a resource of a kind not listed in res */
    char             entry[64];
    rsx_vk_stage_var in[RSX_VK_MAX_STAGE_IO];
    rsx_vk_stage_var out[RSX_VK_MAX_STAGE_IO];
    uint32_t         n_in, n_out;
    int              per_unit_textures;   /* single images at set 0, binding 100..115 */
    int              push_constants;
} rsx_vk_reflect;

typedef struct rsx_vk_pso {
    VkPipeline       pipeline;
    VkPipelineLayout layout;
    int              per_unit;            /* for rsx_vk_gfx_bind.per_unit */
    int              depth_bounds;        /* depth bounds are dynamic state */
} rsx_vk_pso;

typedef struct rsx_vk_pso_entry rsx_vk_pso_entry;

typedef struct rsx_vk_pipelines {
    rsx_vk_bind*          bind;
    VkPipelineCache       cache;
    VkDescriptorSetLayout dsl_pp;
    VkPipelineLayout      layout_pp;
    SRWLOCK               lock;
    rsx_vk_pso_entry**    table;
    uint32_t              count, created, reused;
    int                   cache_loaded;
    int                   cache_managed;
    char                  cache_path[MAX_PATH];
} rsx_vk_pipelines;

/* All int functions: 0 on success, else -1 with the reason on stderr. */
/* Where the driver's cache file goes (NULL or "": .\\scratch). Before the init. */
void rsx_vk_pipelines_cache_dir(const char* dir);
int  rsx_vk_pipelines_init(rsx_vk_pipelines* p, rsx_vk_bind* b);
/* Saves the cache and destroys every pipeline. Before rsx_vk_bind_shutdown. Safe on a zeroed one. */
void rsx_vk_pipelines_shutdown(rsx_vk_pipelines* p);
int  rsx_vk_pipelines_save(rsx_vk_pipelines* p);

/* Thread safe. The same description and shaders give the same pipeline. */
int  rsx_vk_pipeline_graphics(rsx_vk_pipelines* p, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd,
                              rsx_vk_layout_kind kind, int depth_bounds, rsx_vk_pso* out);
int  rsx_vk_pipeline_compute(rsx_vk_pipelines* p, const void* spirv, size_t size,
                             rsx_vk_layout_kind kind, rsx_vk_pso* out);

/* With the caller's layout. layout_id stands for its contents in the cache key:
 * equal contents, equal id. */
int  rsx_vk_pipeline_graphics_layout(rsx_vk_pipelines* p, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd,
                                     VkPipelineLayout layout, uint64_t layout_id, int depth_bounds,
                                     rsx_vk_pso* out);
int  rsx_vk_pipeline_compute_layout(rsx_vk_pipelines* p, const void* spirv, size_t size,
                                    VkPipelineLayout layout, uint64_t layout_id, rsx_vk_pso* out);

int  rsx_vk_spirv_reflect(const void* spirv, size_t size, rsx_vk_reflect* out);

/* Strips fragment Output variables whose Location has no colour attachment.
 * Returns 1 with malloc'd *out_spirv/*out_size, 0 when unchanged, -1 on error. */
int  rsx_vk_spirv_strip_unused_outputs(const void* spirv, size_t size, uint32_t n_color,
                                       const VkFormat* color, void** out_spirv, size_t* out_size);

/* Dynamic rendering. Attachments must be in their attachment layouts.
 * clear_color NULL: the colour targets keep their contents. */
void rsx_vk_cmd_begin_rendering(rsx_vk_device* vk, VkCommandBuffer cmd, uint32_t width, uint32_t height,
                                uint32_t color_count, const VkImageView* colors, VkImageView depth,
                                int has_stencil, const float* clear_color);
void rsx_vk_cmd_end_rendering(rsx_vk_device* vk, VkCommandBuffer cmd);
/* A DirectX 12 viewport and scissor: Y is turned with a negative height. */
void rsx_vk_cmd_viewport(rsx_vk_device* vk, VkCommandBuffer cmd, const D3D12_VIEWPORT* v,
                         const D3D12_RECT* scissor);

/* Start-up test (rsx_vk_pipeline_test.c): the built-in pipelines, one draw, and, with
 * dir set, a pipeline for every saved <name>.vs.txt / <name>.ps.txt pair in it. */
int  rsx_vk_pipeline_test(rsx_vk_pipelines* p, const rsx_vk_shader_hooks* hooks, const char* dir);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_VK_PIPELINE_H */
