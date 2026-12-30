/*
 * ps3recomp - Windows live renderer on Vulkan. See rsx_vk_swapchain.h.
 *
 * The file, in order: messages, swap chain, picture readback, recording,
 * public entry points.
 */
#include "rsx_vk_swapchain.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_LOG(...) fprintf(stderr, "[vulkan] " __VA_ARGS__)

/* ---------------------------------------------------------------------------
 * Messages
 * -------------------------------------------------------------------------*/

/* The tests look for the VK_ERROR_ text. */
static int sc_fail(const char* what, VkResult r)
{
    const char* name = "VK_ERROR_(other)";
    switch (r) {
    case VK_ERROR_DEVICE_LOST:           name = "VK_ERROR_DEVICE_LOST"; break;
    case VK_ERROR_SURFACE_LOST_KHR:      name = "VK_ERROR_SURFACE_LOST_KHR"; break;
    case VK_ERROR_OUT_OF_DATE_KHR:       name = "VK_ERROR_OUT_OF_DATE_KHR"; break;
    case VK_ERROR_OUT_OF_HOST_MEMORY:    name = "VK_ERROR_OUT_OF_HOST_MEMORY"; break;
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:  name = "VK_ERROR_OUT_OF_DEVICE_MEMORY"; break;
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: name = "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR"; break;
    default: break;
    }
    VK_LOG("%s failed: %s (VkResult %d)\n", what, name, (int)r);
    fflush(stderr);
    return -1;
}

/* A failure that a new swap chain may cure: the window is changing size or mode
 * on another thread. Returns 1 (not now: the next present tries again), or -1 at
 * the start, for a lost device, for no memory, and after two minutes of failures. */
#define SC_GIVE_UP_MS 120000u
static int sc_soft(rsx_vk_swapchain* sc, const char* what, VkResult r)
{
    if (!IsWindow(sc->hwnd))
        return 1;
    const ULONGLONG now = GetTickCount64();
    if (!sc->fails)
        sc->failed_at = now;
    if (!sc->started || r == VK_ERROR_DEVICE_LOST || r == VK_ERROR_OUT_OF_HOST_MEMORY ||
        r == VK_ERROR_OUT_OF_DEVICE_MEMORY || now - sc->failed_at > SC_GIVE_UP_MS)
        return sc_fail(what, r);
    if (r == VK_ERROR_SURFACE_LOST_KHR)
        sc->surface_lost = 1;
    sc->rebuild = 1;
    if (sc->fails++ < 4) {
        VK_LOG("%s: VkResult %d, the next frame tries again\n", what, (int)r);
        fflush(stderr);
    } else {
        sc->retry_at = now + 250u;   /* it lasts: four tries a second */
    }
    return 1;
}

/* ---------------------------------------------------------------------------
 * Swap chain
 * -------------------------------------------------------------------------*/
static int sc_pick_format(rsx_vk_swapchain* sc, VkSurfaceFormatKHR* out)
{
    rsx_vk_device* vk = sc->vk;
    VkSurfaceFormatKHR* list = NULL;
    uint32_t n = 0;
    int best = -1;
    VkResult r = vk->fn.vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical, vk->surface, &n, NULL);
    if (r != VK_SUCCESS || n == 0)
        return sc_soft(sc, "vkGetPhysicalDeviceSurfaceFormatsKHR", r);
    list = (VkSurfaceFormatKHR*)calloc(n, sizeof *list);
    if (!list)
        return sc_fail("the list of window formats", VK_ERROR_OUT_OF_HOST_MEMORY);
    r = vk->fn.vkGetPhysicalDeviceSurfaceFormatsKHR(vk->physical, vk->surface, &n, list);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        free(list);
        return sc_soft(sc, "vkGetPhysicalDeviceSurfaceFormatsKHR", r);
    }
    /* As the DirectX 12 window: 8 bits, no sRGB conversion. */
    for (uint32_t i = 0; i < n; i++) {
        int score = -1;
        if (list[i].colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            continue;
        if (list[i].format == VK_FORMAT_R8G8B8A8_UNORM) score = 2;
        else if (list[i].format == VK_FORMAT_B8G8R8A8_UNORM) score = 1;
        if (score > best) {
            best = score;
            *out = list[i];
        }
    }
    free(list);
    if (best < 0) {
        VK_LOG("the window has no 8-bit RGBA or BGRA format\n");
        return -1;
    }
    return 0;
}

/* FIFO is always there. Without vsync: IMMEDIATE, or MAILBOX if missing. */
static VkPresentModeKHR sc_pick_mode(rsx_vk_swapchain* sc)
{
    rsx_vk_device* vk = sc->vk;
    VkPresentModeKHR list[16], mode = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t n = 16;
    if (sc->vsync)
        return mode;
    VkResult r = vk->fn.vkGetPhysicalDeviceSurfacePresentModesKHR(vk->physical, vk->surface, &n, list);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE)
        return mode;
    for (uint32_t i = 0; i < n; i++) {
        if (list[i] == VK_PRESENT_MODE_IMMEDIATE_KHR)
            return list[i];
        if (list[i] == VK_PRESENT_MODE_MAILBOX_KHR)
            mode = list[i];
    }
    return mode;
}

/* The device must be idle. */
static void sc_release_images(rsx_vk_swapchain* sc)
{
    rsx_vk_device* vk = sc->vk;
    if (sc->handle)
        vk->fn.vkDestroySwapchainKHR(vk->device, sc->handle, NULL);
    sc->handle = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < RSX_VK_MAX_IMAGES; i++) {
        if (sc->rendered[i])
            vk->fn.vkDestroySemaphore(vk->device, sc->rendered[i], NULL);
        sc->rendered[i] = VK_NULL_HANDLE;
        sc->images[i] = VK_NULL_HANDLE;
    }
    sc->image_count = 0;
}

/* Makes the swap chain, or a new one for a changed window.
 * 0: ready, 1: the window has no size now (minimized), -1: error. */
static int sc_build(rsx_vk_swapchain* sc)
{
    rsx_vk_device* vk = sc->vk;
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR format = {0};
    const VkImageUsageFlags need = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    VkResult r;
    if (sc->surface_lost) {
        r = vk->fn.vkDeviceWaitIdle(vk->device);
        if (r != VK_SUCCESS)
            return sc_fail("vkDeviceWaitIdle", r);
        sc_release_images(sc);
        if (rsx_vk_device_new_surface(vk, sc->hwnd))
            return sc_soft(sc, "a new window surface", VK_ERROR_SURFACE_LOST_KHR);
        sc->surface_lost = 0;
    }
    r = vk->fn.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk->physical, vk->surface, &caps);
    if (r != VK_SUCCESS)
        return sc_soft(sc, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", r);

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        RECT rc = {0};
        GetClientRect(sc->hwnd, &rc);
        extent.width = (uint32_t)(rc.right - rc.left);
        extent.height = (uint32_t)(rc.bottom - rc.top);
    }
    if (extent.width == 0 || extent.height == 0)
        return 1;
    if ((caps.supportedUsageFlags & need) != need) {
        VK_LOG("the window images cannot be cleared (usage flags 0x%X)\n",
               (unsigned)caps.supportedUsageFlags);
        return -1;
    }
    const int no_format = sc_pick_format(sc, &format);
    if (no_format)
        return no_format;

    uint32_t count = caps.minImageCount > 3 ? caps.minImageCount : 3;
    if (caps.maxImageCount && count > caps.maxImageCount)
        count = caps.maxImageCount;
    VkCompositeAlphaFlagsKHR alpha = caps.supportedCompositeAlpha;
    alpha = (alpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                                         : (alpha & (~alpha + 1u));
    sc->can_read = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;

    if (sc->handle) {
        r = vk->fn.vkDeviceWaitIdle(vk->device);
        if (r != VK_SUCCESS)
            return sc_fail("vkDeviceWaitIdle", r);
    }
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = vk->surface,
        .minImageCount = count,
        .imageFormat = format.format,
        .imageColorSpace = format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = need | (sc->can_read ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u),
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform,
        .compositeAlpha = (VkCompositeAlphaFlagBitsKHR)alpha,
        .presentMode = sc_pick_mode(sc),
        .clipped = VK_TRUE,
        .oldSwapchain = sc->handle,
    };
    VkSwapchainKHR made = VK_NULL_HANDLE;
    r = vk->fn.vkCreateSwapchainKHR(vk->device, &ci, NULL, &made);
    sc_release_images(sc);   /* the old one is retired, also when this failed */
    if (r != VK_SUCCESS)
        return sc_soft(sc, "vkCreateSwapchainKHR", r);
    sc->handle = made;
    sc->format = format.format;
    sc->extent = extent;

    uint32_t n = 0;
    r = vk->fn.vkGetSwapchainImagesKHR(vk->device, sc->handle, &n, NULL);
    if (r != VK_SUCCESS)
        return sc_soft(sc, "vkGetSwapchainImagesKHR", r);
    if (n == 0 || n > RSX_VK_MAX_IMAGES) {
        VK_LOG("the swap chain has %u images, 1 to %d can be used\n", n, RSX_VK_MAX_IMAGES);
        return -1;
    }
    r = vk->fn.vkGetSwapchainImagesKHR(vk->device, sc->handle, &n, sc->images);
    if (r != VK_SUCCESS)
        return sc_soft(sc, "vkGetSwapchainImagesKHR", r);
    sc->image_count = n;
    for (uint32_t i = 0; i < n; i++) {
        VkSemaphoreCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        r = vk->fn.vkCreateSemaphore(vk->device, &si, NULL, &sc->rendered[i]);
        if (r != VK_SUCCESS)
            return sc_fail("vkCreateSemaphore", r);
    }
    sc->rebuild = 0;
    VK_LOG("swap chain: %ux%u, %u images, format %d, present mode %d\n",
           extent.width, extent.height, n, (int)sc->format, (int)ci.presentMode);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Picture readback (LD_FRAME_DUMP)
 * -------------------------------------------------------------------------*/
typedef struct sc_readback {
    VkBuffer       buffer;
    VkDeviceMemory memory;
    void*          mapped;
} sc_readback;

static void sc_readback_free(rsx_vk_device* vk, sc_readback* rb)
{
    if (rb->buffer)
        vk->fn.vkDestroyBuffer(vk->device, rb->buffer, NULL);
    if (rb->memory)
        vk->fn.vkFreeMemory(vk->device, rb->memory, NULL);   /* unmaps it too */
    memset(rb, 0, sizeof *rb);
}

static int sc_readback_make(rsx_vk_swapchain* sc, sc_readback* rb)
{
    rsx_vk_device* vk = sc->vk;
    const VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)sc->extent.width * sc->extent.height * 4u,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties mem;
    uint32_t type = UINT32_MAX;

    VkResult r = vk->fn.vkCreateBuffer(vk->device, &bi, NULL, &rb->buffer);
    if (r != VK_SUCCESS) {
        rb->buffer = VK_NULL_HANDLE;
        return sc_fail("vkCreateBuffer (picture)", r);
    }
    vk->fn.vkGetBufferMemoryRequirements(vk->device, rb->buffer, &req);
    vk->fn.vkGetPhysicalDeviceMemoryProperties(vk->physical, &mem);
    for (uint32_t i = 0; i < mem.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags f = mem.memoryTypes[i].propertyFlags;
        if (!(req.memoryTypeBits & (1u << i)) || (f & need) != need)
            continue;
        if (type == UINT32_MAX || (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
            type = i;
        if (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
            break;
    }
    if (type == UINT32_MAX) {
        VK_LOG("no memory type for reading a picture back\n");
        sc_readback_free(vk, rb);
        return -1;
    }
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = type,
    };
    r = vk->fn.vkAllocateMemory(vk->device, &ai, NULL, &rb->memory);
    if (r != VK_SUCCESS)
        rb->memory = VK_NULL_HANDLE;
    if (r == VK_SUCCESS)
        r = vk->fn.vkBindBufferMemory(vk->device, rb->buffer, rb->memory, 0);
    if (r == VK_SUCCESS)
        r = vk->fn.vkMapMemory(vk->device, rb->memory, 0, VK_WHOLE_SIZE, 0, &rb->mapped);
    if (r != VK_SUCCESS) {
        sc_readback_free(vk, rb);
        return sc_fail("memory for a picture", r);
    }
    return 0;
}

static void sc_write_ppm(const char* path, const uint8_t* px, uint32_t w, uint32_t h, int bgra)
{
    uint8_t* row = (uint8_t*)malloc((size_t)w * 3u);
    FILE* f = row ? fopen(path, "wb") : NULL;
    int ok = f != NULL;
    if (f) {
        ok = fprintf(f, "P6\n%u %u\n255\n", w, h) > 0;
        for (uint32_t y = 0; y < h && ok; y++) {
            const uint8_t* s = px + (size_t)y * w * 4u;
            for (uint32_t x = 0; x < w; x++, s += 4) {
                row[x * 3u + 0] = s[bgra ? 2 : 0];
                row[x * 3u + 1] = s[1];
                row[x * 3u + 2] = s[bgra ? 0 : 2];
            }
            ok = fwrite(row, 3, w, f) == w;
        }
        if (fclose(f) != 0)
            ok = 0;
    }
    free(row);
    if (ok)
        VK_LOG("picture: %s, first pixel %u,%u,%u\n", path, px[bgra ? 2 : 0], px[1], px[bgra ? 0 : 2]);
    else
        VK_LOG("could not write the picture %s\n", path);
}

/* ---------------------------------------------------------------------------
 * Recording
 * -------------------------------------------------------------------------*/
static void sc_barrier(rsx_vk_device* vk, VkCommandBuffer cmd, VkImage image,
                       VkImageLayout from, VkAccessFlags2 src_access,
                       VkImageLayout to, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access)
{
    VkImageMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        /* Also the stage the acquire semaphore is waited at, so the first
         * barrier comes after the acquire. */
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = from,
        .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    VkDependencyInfo dep = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &b,
    };
    vk->fn.vkCmdPipelineBarrier2(cmd, &dep);
}

static VkResult sc_record(rsx_vk_swapchain* sc, rsx_vk_frame* f, VkImage image,
                          const float rgb[3], VkImage source, VkExtent2D source_size,
                          VkBuffer copy_to)
{
    rsx_vk_device* vk = sc->vk;
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VkResult r = vk->fn.vkResetCommandPool(vk->device, f->pool, 0);
    if (r == VK_SUCCESS)
        r = vk->fn.vkBeginCommandBuffer(f->cmd, &bi);
    if (r != VK_SUCCESS)
        return r;

    const VkClearColorValue color = { .float32 = { rgb[0], rgb[1], rgb[2], 1.0f } };
    const VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageLayout layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    sc_barrier(vk, f->cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, 0, layout,
               VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (source) {
        const int same = source_size.width == sc->extent.width &&
                         source_size.height == sc->extent.height;
        if (same && sc->format == VK_FORMAT_R8G8B8A8_UNORM) {
            const VkImageCopy copy = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .extent = { sc->extent.width, sc->extent.height, 1 },
            };
            vk->fn.vkCmdCopyImage(f->cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  image, layout, 1, &copy);
        } else {
            const VkImageBlit blit = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffsets = { { 0, 0, 0 }, { (int32_t)source_size.width, (int32_t)source_size.height, 1 } },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstOffsets = { { 0, 0, 0 }, { (int32_t)sc->extent.width, (int32_t)sc->extent.height, 1 } },
            };
            vk->fn.vkCmdBlitImage(f->cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, layout,
                                  1, &blit, same ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        }
    } else {
        vk->fn.vkCmdClearColorImage(f->cmd, image, layout, &color, 1, &all);
    }

    if (copy_to) {
        sc_barrier(vk, f->cmd, image, layout, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { sc->extent.width, sc->extent.height, 1 },
        };
        vk->fn.vkCmdCopyImageToBuffer(f->cmd, image, layout, copy_to, 1, &region);
        VkMemoryBarrier2 host = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
            .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
        };
        VkDependencyInfo dep = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &host,
        };
        vk->fn.vkCmdPipelineBarrier2(f->cmd, &dep);
    }
    sc_barrier(vk, f->cmd, image, layout, copy_to ? 0 : VK_ACCESS_2_TRANSFER_WRITE_BIT,
               VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_NONE, 0);
    return vk->fn.vkEndCommandBuffer(f->cmd);
}

/* ---------------------------------------------------------------------------
 * Public entry points
 * -------------------------------------------------------------------------*/
int rsx_vk_swapchain_init(rsx_vk_swapchain* sc, rsx_vk_device* vk, void* hwnd, int vsync)
{
    VkResult r = VK_SUCCESS;
    memset(sc, 0, sizeof *sc);
    sc->vk = vk;
    sc->hwnd = (HWND)hwnd;
    sc->vsync = vsync;

    for (uint32_t i = 0; i < RSX_VK_FRAMES; i++) {
        rsx_vk_frame* f = &sc->frames[i];
        VkCommandPoolCreateInfo pi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = vk->queue_family,
        };
        VkSemaphoreCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkFenceCreateInfo fi = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,   /* the first wait returns at once */
        };
        r = vk->fn.vkCreateCommandPool(vk->device, &pi, NULL, &f->pool);
        if (r == VK_SUCCESS) {
            VkCommandBufferAllocateInfo ai = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = f->pool,
                .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                .commandBufferCount = 1,
            };
            r = vk->fn.vkAllocateCommandBuffers(vk->device, &ai, &f->cmd);
        }
        if (r == VK_SUCCESS)
            r = vk->fn.vkCreateSemaphore(vk->device, &si, NULL, &f->acquired);
        if (r == VK_SUCCESS)
            r = vk->fn.vkCreateFence(vk->device, &fi, NULL, &f->done);
        if (r != VK_SUCCESS) {
            sc_fail("making the frame objects", r);
            rsx_vk_swapchain_shutdown(sc);
            return -1;
        }
    }
    const int built = sc_build(sc);
    if (built < 0) {
        rsx_vk_swapchain_shutdown(sc);
        return -1;
    }
    sc->rebuild = built;   /* started minimized: made at the first present */
    sc->started = 1;
    return 0;
}

int rsx_vk_swapchain_present(rsx_vk_swapchain* sc, const float rgb[3], VkImage source,
                             VkExtent2D source_size, const char* dump_path)
{
    rsx_vk_device* vk = sc->vk;
    rsx_vk_frame* f;
    sc_readback rb = {0};
    uint32_t index = 0;
    VkResult r;

    if (!vk || !IsWindow(sc->hwnd))
        return 0;
    if (sc->retry_at && GetTickCount64() < sc->retry_at)
        return 0;
    sc->retry_at = 0;
    f = &sc->frames[sc->frame];
    r = vk->fn.vkWaitForFences(vk->device, 1, &f->done, VK_TRUE, sc->no_wait ? 0 : UINT64_MAX);
    if (r == VK_TIMEOUT)
        return 0;
    if (r != VK_SUCCESS)
        return sc_fail("vkWaitForFences", r);

    for (int tries = 0;; tries++) {
        if (sc->rebuild || !sc->handle) {
            const int built = sc_build(sc);
            if (built) {
                sc->rebuild = 1;
                return built < 0 ? -1 : 0;
            }
        }
        r = vk->fn.vkAcquireNextImageKHR(vk->device, sc->handle, sc->no_wait ? 0 : 1000000000ull, f->acquired,
                                         VK_NULL_HANDLE, &index);
        if (r == VK_SUCCESS)
            break;
        if (r == VK_SUBOPTIMAL_KHR) {   /* usable: a new one after this frame */
            sc->rebuild = 1;
            break;
        }
        if (r == VK_TIMEOUT || r == VK_NOT_READY)
            return 0;
        if (r != VK_ERROR_OUT_OF_DATE_KHR)
            return sc_soft(sc, "vkAcquireNextImageKHR", r) < 0 ? -1 : 0;
        sc->rebuild = 1;
        if (tries)
            return 0;   /* the size is still changing: the next present tries again */
    }

    if (dump_path && !sc->can_read) {
        VK_LOG("no picture: the window images cannot be read back\n");
        dump_path = NULL;
    }
    if (dump_path && sc_readback_make(sc, &rb))
        dump_path = NULL;

    r = sc_record(sc, f, sc->images[index], rgb, source, source_size, rb.buffer);
    if (r == VK_SUCCESS)
        r = vk->fn.vkResetFences(vk->device, 1, &f->done);
    if (r != VK_SUCCESS) {
        sc_readback_free(vk, &rb);
        return sc_fail("recording a frame", r);
    }

    VkSemaphoreSubmitInfo wait = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = f->acquired,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
    };
    VkSemaphoreSubmitInfo signal = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = sc->rendered[index],
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    VkCommandBufferSubmitInfo cmd = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = f->cmd,
    };
    VkSubmitInfo2 submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = 1,
        .pWaitSemaphoreInfos = &wait,
        .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &cmd,
        .signalSemaphoreInfoCount = 1,
        .pSignalSemaphoreInfos = &signal,
    };
    r = vk->fn.vkQueueSubmit2(vk->queue, 1, &submit, f->done);
    if (r != VK_SUCCESS) {
        sc_readback_free(vk, &rb);
        return sc_fail("vkQueueSubmit2", r);
    }
    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &sc->rendered[index],
        .swapchainCount = 1,
        .pSwapchains = &sc->handle,
        .pImageIndices = &index,
    };
    const VkResult shown = vk->fn.vkQueuePresentKHR(vk->queue, &pi);
    sc->frame = (sc->frame + 1) % RSX_VK_FRAMES;

    if (dump_path) {
        r = vk->fn.vkWaitForFences(vk->device, 1, &f->done, VK_TRUE, UINT64_MAX);
        if (r != VK_SUCCESS)   /* the buffer may still be in use: not freed */
            return sc_fail("vkWaitForFences (picture)", r);
        sc_write_ppm(dump_path, (const uint8_t*)rb.mapped, sc->extent.width, sc->extent.height,
                     sc->format == VK_FORMAT_B8G8R8A8_UNORM);
        sc_readback_free(vk, &rb);
    }

    if (shown == VK_SUCCESS || shown == VK_SUBOPTIMAL_KHR)
        sc->fails = 0;
    if (shown == VK_SUCCESS)
        return 1;
    if (shown == VK_SUBOPTIMAL_KHR || shown == VK_ERROR_OUT_OF_DATE_KHR) {
        sc->rebuild = 1;
        return shown == VK_SUBOPTIMAL_KHR;
    }
    return sc_soft(sc, "vkQueuePresentKHR", shown) < 0 ? -1 : 0;
}

void rsx_vk_swapchain_shutdown(rsx_vk_swapchain* sc)
{
    rsx_vk_device* vk = sc->vk;
    if (!vk || !vk->device) {
        memset(sc, 0, sizeof *sc);
        return;
    }
    vk->fn.vkDeviceWaitIdle(vk->device);
    sc_release_images(sc);
    for (uint32_t i = 0; i < RSX_VK_FRAMES; i++) {
        rsx_vk_frame* f = &sc->frames[i];
        if (f->done)
            vk->fn.vkDestroyFence(vk->device, f->done, NULL);
        if (f->acquired)
            vk->fn.vkDestroySemaphore(vk->device, f->acquired, NULL);
        if (f->pool)
            vk->fn.vkDestroyCommandPool(vk->device, f->pool, NULL);   /* and its command buffer */
    }
    memset(sc, 0, sizeof *sc);
}
