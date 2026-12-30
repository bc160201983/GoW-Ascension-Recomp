/*
 * ps3recomp - Windows live renderer on Vulkan: frame and command recording.
 *
 * Each frame in flight has its own command pool, command buffer and upload
 * buffer. A timeline semaphore numbers the submits, as a DirectX 12 fence does:
 * a frame is recorded again only after the graphics card reached its number.
 *
 * Render targets are set as in DirectX 12 (rsx_vk_cmd_targets). Dynamic
 * rendering starts at the first draw or clear and ends at the next barrier,
 * copy, target change or submit.
 *
 * A surface has one layout for the whole image, and must not be sampled while
 * it is a target. Not thread safe: the caller holds the lock that guards the
 * queue (rsx_vk_live.c).
 */
#ifndef PS3RECOMP_RSX_VK_CMD_H
#define PS3RECOMP_RSX_VK_CMD_H

#include "rsx_vk_pipeline.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RSX_VK_MAX_COLOR      8u
#define RSX_VK_MAX_VERTEX    16u
#define RSX_VK_UPLOAD_BYTES  ((VkDeviceSize)64 << 20)   /* of one frame */

/* An image that is drawn to, with the layout it is in now. */
typedef struct rsx_vk_surface {
    rsx_vk_image  image;
    VkImageView   target;    /* as colour or depth/stencil attachment */
    VkImageView   sampled;   /* as a texture (the depth part of depth/stencil) */
    VkImageLayout layout;
} rsx_vk_surface;

/* Bytes in the frame's upload buffer. Valid until the frame is submitted. */
typedef struct rsx_vk_slice {
    VkBuffer     buffer;
    VkDeviceSize offset, size;
} rsx_vk_slice;

typedef struct rsx_vk_cmd_frame {
    VkCommandPool   pool;
    VkCommandBuffer cmd;
    rsx_vk_buffer   upload;
    VkDeviceSize    used;
    uint64_t        value;     /* timeline number of its last submit, 0: none */
} rsx_vk_cmd_frame;

typedef struct rsx_vk_cmd {
    rsx_vk_device*   vk;
    rsx_vk_memory*   mem;
    rsx_vk_bind*     bind;
    VkSemaphore      timeline;
    uint64_t         submitted;
    rsx_vk_cmd_frame frames[RSX_VK_FRAMES];
    uint32_t         frame;
    int              recording;
    /* render targets */
    rsx_vk_surface*  color[RSX_VK_MAX_COLOR];
    uint32_t         n_color;
    rsx_vk_surface*  depth;
    int              rendering;
    uint32_t         width, height;   /* render area */
    /* state */
    rsx_vk_pso       pso;
    D3D12_VIEWPORT   viewport;
    D3D12_RECT       scissor;
    uint32_t         stencil_ref;
    float            blend[4];
    float            depth_lo, depth_hi;
    int              dirty;           /* dynamic state must be set again */
} rsx_vk_cmd;

/* All int functions: 0 on success, else -1 with the reason on stderr. */
int  rsx_vk_cmd_init(rsx_vk_cmd* c, rsx_vk_bind* bind, VkDeviceSize upload_bytes);
/* Waits for the device. Safe on a zeroed one. */
void rsx_vk_cmd_shutdown(rsx_vk_cmd* c);

/* A colour or depth/stencil target by its DirectX format. */
int  rsx_vk_surface_make(rsx_vk_cmd* c, DXGI_FORMAT format, uint32_t width, uint32_t height,
                         rsx_vk_surface* out);
/* The graphics card must be done with it. Safe on a zeroed one. */
void rsx_vk_surface_free(rsx_vk_cmd* c, rsx_vk_surface* s);

/* Starts the next frame: waits until the graphics card is done with its slot. */
int  rsx_vk_cmd_begin(rsx_vk_cmd* c);
int  rsx_vk_cmd_submit(rsx_vk_cmd* c);
/* Waits for everything this recorder submitted. */
int  rsx_vk_cmd_wait(rsx_vk_cmd* c);

/* Copies data into the frame's upload buffer. -1 when it is full. */
int  rsx_vk_cmd_upload(rsx_vk_cmd* c, const void* data, VkDeviceSize size, VkDeviceSize align,
                       rsx_vk_slice* out);

void rsx_vk_cmd_layout(rsx_vk_cmd* c, rsx_vk_surface* s, VkImageLayout to);
void rsx_vk_cmd_targets(rsx_vk_cmd* c, uint32_t n_color, rsx_vk_surface* const* colors,
                        rsx_vk_surface* depth);
/* rect NULL: the whole surface. */
void rsx_vk_cmd_clear_color(rsx_vk_cmd* c, rsx_vk_surface* s, const float rgba[4],
                            const D3D12_RECT* rect);
void rsx_vk_cmd_clear_depth(rsx_vk_cmd* c, rsx_vk_surface* s, VkImageAspectFlags aspects,
                            float depth, uint8_t stencil, const D3D12_RECT* rect);

void rsx_vk_cmd_pipeline(rsx_vk_cmd* c, const rsx_vk_pso* pso);
/* For RSX_VK_PL_GAME pipelines, after rsx_vk_cmd_pipeline. */
int  rsx_vk_cmd_bindings(rsx_vk_cmd* c, const rsx_vk_gfx_bind* state);
void rsx_vk_cmd_vertex_buffer(rsx_vk_cmd* c, uint32_t slot, const rsx_vk_slice* s, uint32_t stride);
void rsx_vk_cmd_index_buffer(rsx_vk_cmd* c, const rsx_vk_slice* s, VkIndexType type);
void rsx_vk_cmd_set_viewport(rsx_vk_cmd* c, const D3D12_VIEWPORT* v);
void rsx_vk_cmd_set_scissor(rsx_vk_cmd* c, const D3D12_RECT* r);
void rsx_vk_cmd_set_stencil_ref(rsx_vk_cmd* c, uint32_t ref);
void rsx_vk_cmd_set_blend_factor(rsx_vk_cmd* c, const float rgba[4]);
void rsx_vk_cmd_set_depth_bounds(rsx_vk_cmd* c, float lo, float hi);
int  rsx_vk_cmd_draw(rsx_vk_cmd* c, uint32_t vertices, uint32_t first_vertex);
int  rsx_vk_cmd_draw_indexed(rsx_vk_cmd* c, uint32_t indices, uint32_t first_index,
                             int32_t base_vertex);

/* Copies one aspect of the surface into a readback buffer, readable by the
 * processor after rsx_vk_cmd_wait. row_pitch is in bytes. */
int  rsx_vk_cmd_readback(rsx_vk_cmd* c, rsx_vk_surface* s, VkImageAspectFlags aspect,
                         const rsx_vk_buffer* to, VkDeviceSize offset, VkDeviceSize row_pitch);

/* Start-up drawing test (rsx_vk_cmd_test.c). Needs a ready DXC. */
int  rsx_vk_cmd_test(rsx_vk_cmd* c, rsx_vk_pipelines* p);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_VK_CMD_H */
