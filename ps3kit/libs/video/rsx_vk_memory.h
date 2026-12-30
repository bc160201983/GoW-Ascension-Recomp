/*
 * ps3recomp - Windows live renderer on Vulkan: buffers, images and their memory.
 *
 * Both are placed in larger memory blocks, not one allocation each. Upload and
 * readback memory stays mapped. Images never share a block with buffers, so
 * bufferImageGranularity does not matter.
 *
 * Making and freeing is thread safe. Submitting is not: the caller holds the
 * lock that guards the queue (rsx_vk_live.c).
 */
#ifndef PS3RECOMP_RSX_VK_MEMORY_H
#define PS3RECOMP_RSX_VK_MEMORY_H

#include "rsx_vk_device.h"
#include "rsx_vk_format.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum rsx_vk_mem_use {
    RSX_VK_MEM_DEVICE,     /* on the graphics card, not mapped */
    RSX_VK_MEM_UPLOAD,     /* mapped: the processor writes, the graphics card reads */
    RSX_VK_MEM_READBACK,   /* mapped: the graphics card writes, the processor reads */
    RSX_VK_MEM_USES
} rsx_vk_mem_use;

typedef struct rsx_vk_block rsx_vk_block;

typedef struct rsx_vk_memory {
    rsx_vk_device*                   vk;
    SRWLOCK                          lock;     /* guards blocks; zero is SRWLOCK_INIT */
    VkPhysicalDeviceMemoryProperties props;
    VkDeviceSize                     atom;     /* nonCoherentAtomSize, a power of two */
    VkFormat                         depth24;  /* used for 24-bit depth with stencil */
    rsx_vk_block*                    blocks;
} rsx_vk_memory;

typedef struct rsx_vk_buffer {
    VkBuffer      handle;
    VkDeviceSize  size;       /* as asked for */
    void*         mapped;     /* NULL for RSX_VK_MEM_DEVICE */
    int           coherent;   /* 1: host-coherent block */
    rsx_vk_block* block;
    VkDeviceSize  offset;     /* of its memory in the block */
    VkDeviceSize  reserved;   /* bytes taken from the block */
} rsx_vk_buffer;

/* Everything must be filled in: a 2D texture has depth 1 and at least 1 layer. */
typedef struct rsx_vk_image_desc {
    DXGI_FORMAT        format;
    VkImageType        type;
    uint32_t           width, height, depth, mips, layers;
    VkImageUsageFlags  usage;
    VkImageCreateFlags flags;     /* cube, or views with another format */
} rsx_vk_image_desc;

/* Always optimal tiling, one sample, on the graphics card. */
typedef struct rsx_vk_image {
    VkImage       handle;
    rsx_vk_format format;
    uint32_t      width, height, depth, mips, layers;
    rsx_vk_block* block;
    VkDeviceSize  offset;     /* of its memory in the block */
    VkDeviceSize  reserved;   /* bytes taken from the block */
} rsx_vk_image;

/* All int functions: 0 on success, else -1 with the reason on stderr. */

/* vk must stay until the shutdown. */
int  rsx_vk_memory_init(rsx_vk_memory* m, rsx_vk_device* vk);

/* Waits for the device, then frees every block. Buffers and images must be freed first.
 * Safe on a zeroed one. */
void rsx_vk_memory_shutdown(rsx_vk_memory* m);

int  rsx_vk_buffer_make(rsx_vk_memory* m, VkDeviceSize size, VkBufferUsageFlags usage,
                        rsx_vk_mem_use use, rsx_vk_buffer* out);

/* The graphics card must be done with it. Safe on a zeroed one. */
void rsx_vk_buffer_free(rsx_vk_memory* m, rsx_vk_buffer* b);

/* For direct use of b->mapped: flush after writing and before the submit,
 * invalidate after the fence and before reading. */
int  rsx_vk_buffer_flush(rsx_vk_memory* m, const rsx_vk_buffer* b, VkDeviceSize offset, VkDeviceSize size);
int  rsx_vk_buffer_invalidate(rsx_vk_memory* m, const rsx_vk_buffer* b, VkDeviceSize offset, VkDeviceSize size);

/* Copy and flush, or invalidate and copy. */
int  rsx_vk_buffer_write(rsx_vk_memory* m, const rsx_vk_buffer* b, VkDeviceSize offset,
                         const void* data, VkDeviceSize size);
int  rsx_vk_buffer_read(rsx_vk_memory* m, const rsx_vk_buffer* b, VkDeviceSize offset,
                        void* data, VkDeviceSize size);

/* A barrier for the whole buffer. */
void rsx_vk_cmd_buffer_barrier(rsx_vk_device* vk, VkCommandBuffer cmd, const rsx_vk_buffer* b,
                               VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                               VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access);

/* A new image has the layout UNDEFINED: move it before the first use. */
int  rsx_vk_image_make(rsx_vk_memory* m, const rsx_vk_image_desc* d, rsx_vk_image* out);

/* The graphics card must be done with it. Safe on a zeroed one. */
void rsx_vk_image_free(rsx_vk_memory* m, rsx_vk_image* img);

/* Moves the image to another layout, after all earlier work that the old layout
 * allows and before all later work that the new one allows. From UNDEFINED the
 * contents are lost. range NULL: the whole image. */
void rsx_vk_cmd_image_layout(rsx_vk_device* vk, VkCommandBuffer cmd, const rsx_vk_image* img,
                             const VkImageSubresourceRange* range,
                             VkImageLayout from, VkImageLayout to);

/* The size of one mip level in a buffer: bytes in a row without padding, and
 * rows in a slice (rows of blocks for BC). */
void rsx_vk_image_rows(const rsx_vk_image* img, VkImageAspectFlags aspect, uint32_t mip,
                       VkDeviceSize* row_bytes, uint32_t* rows);

/* Describes a copy of one whole mip level of one layer, to or from b at offset.
 * row_pitch is in bytes, as in DirectX 12; the copy gets it in pixels. Slices of
 * a 3D image follow each other without a gap. */
int  rsx_vk_image_region(const rsx_vk_image* img, VkImageAspectFlags aspect, uint32_t mip,
                         uint32_t layer, const rsx_vk_buffer* b, VkDeviceSize offset,
                         VkDeviceSize row_pitch, VkBufferImageCopy* out);

/* The image must be in the layout TRANSFER_DST_OPTIMAL. */
void rsx_vk_cmd_image_upload(rsx_vk_device* vk, VkCommandBuffer cmd, const rsx_vk_buffer* from,
                             const rsx_vk_image* to, uint32_t count, const VkBufferImageCopy* regions);
/* The image must be in the layout TRANSFER_SRC_OPTIMAL. */
void rsx_vk_cmd_image_readback(rsx_vk_device* vk, VkCommandBuffer cmd, const rsx_vk_image* from,
                               const rsx_vk_buffer* to, uint32_t count, const VkBufferImageCopy* regions);

/* Commands that run once, with a wait for the end. For start-up and tests: it
 * stalls, so not for every frame. */
typedef struct rsx_vk_oneshot {
    VkCommandPool   pool;
    VkCommandBuffer cmd;
    VkFence         done;
} rsx_vk_oneshot;

int  rsx_vk_oneshot_begin(rsx_vk_device* vk, rsx_vk_oneshot* o);
/* Submits, waits and releases o, also on failure. */
int  rsx_vk_oneshot_finish(rsx_vk_device* vk, rsx_vk_oneshot* o);

/* Sends a pattern through upload, device-local and readback buffers and compares
 * every byte. The result is on stderr. Run at start when validation is on. */
int  rsx_vk_memory_test(rsx_vk_memory* m);

/* The same for textures: upload buffer, image, readback buffer. */
int  rsx_vk_texture_test(rsx_vk_memory* m);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_VK_MEMORY_H */
