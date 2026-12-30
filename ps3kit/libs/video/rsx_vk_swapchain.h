/*
 * ps3recomp - Windows live renderer on Vulkan: the window's swap chain.
 *
 * Milestone 1: each present clears the window image to one colour. Not thread
 * safe: the caller (rsx_vk_live.c) holds a lock.
 */
#ifndef PS3RECOMP_RSX_VK_SWAPCHAIN_H
#define PS3RECOMP_RSX_VK_SWAPCHAIN_H

#include "rsx_vk_device.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RSX_VK_FRAMES     2   /* frames being worked on at once */
#define RSX_VK_MAX_IMAGES 8

typedef struct rsx_vk_frame {
    VkCommandPool   pool;
    VkCommandBuffer cmd;
    VkSemaphore     acquired;   /* the window image is ours */
    VkFence         done;       /* the graphics card finished this frame */
} rsx_vk_frame;

typedef struct rsx_vk_swapchain {
    rsx_vk_device* vk;
    HWND           hwnd;
    int            vsync;
    int            rebuild;     /* the window changed: make a new one first */
    int            can_read;    /* the images can be copied (LD_FRAME_DUMP) */
    int            no_wait;     /* skip the present instead of waiting (loading screens) */
    int            started;     /* made once: a later failure is tried again */
    int            fails;       /* failures in a row since the last picture */
    ULONGLONG      failed_at, retry_at;   /* the first of them; no new try before this time (ms) */
    int            surface_lost;
    VkSwapchainKHR handle;
    VkFormat       format;
    VkExtent2D     extent;
    uint32_t       image_count;
    VkImage        images[RSX_VK_MAX_IMAGES];
    /* One per image, not per frame: a present may still wait on it until the
     * same image is acquired again. */
    VkSemaphore    rendered[RSX_VK_MAX_IMAGES];
    rsx_vk_frame   frames[RSX_VK_FRAMES];
    uint32_t       frame;
} rsx_vk_swapchain;

/* Returns 0 on success; on failure the reason is on stderr and -1 is returned.
 * vk and the window must stay until the shutdown. */
int  rsx_vk_swapchain_init(rsx_vk_swapchain* sc, rsx_vk_device* vk, void* hwnd, int vsync);

/* Copies source, scaled to the window, into the next window image and presents
 * it; without a source the image is cleared to rgb. The source is a colour image
 * in the layout TRANSFER_SRC_OPTIMAL, written by earlier work on the queue.
 * With dump_path, also reads the window image back into a .ppm file.
 * Returns 1 when presented, 0 when there was nothing to present to (minimized,
 * closing, or changing size), -1 on an error, which is on stderr. */
int  rsx_vk_swapchain_present(rsx_vk_swapchain* sc, const float rgb[3], VkImage source,
                              VkExtent2D source_size, const char* dump_path);

/* Waits for the device, then releases everything. Safe on a zeroed one. */
void rsx_vk_swapchain_shutdown(rsx_vk_swapchain* sc);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_VK_SWAPCHAIN_H */
