/*
 * ps3recomp - Windows live renderer on Vulkan: loader, instance, device, queue.
 *
 * vulkan-1.dll is loaded at run time, so a PC without Vulkan still starts with
 * DirectX 12. Nothing here runs unless rsx_vk_device_init() is called.
 *
 * Environment:
 *   RSX_VULKAN_GPU=<text>       use the graphics card whose name contains <text>
 *   RSX_VULKAN_VALIDATION=1     turn the validation layer on, 0 = off. Not set: on
 *                               only if VK_INSTANCE_LAYERS names the layer
 */
#ifndef PS3RECOMP_RSX_VK_DEVICE_H
#define PS3RECOMP_RSX_VK_DEVICE_H

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Entry points, by the level they are loaded at. Add a name here to use it as
 * vk->fn.<name>. Every one of them is required: init fails if one is missing. */
#define RSX_VK_GLOBAL_FNS(X) \
    X(vkCreateInstance) \
    X(vkEnumerateInstanceExtensionProperties) \
    X(vkEnumerateInstanceLayerProperties)
#define RSX_VK_INSTANCE_FNS(X) \
    X(vkDestroyInstance) \
    X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceProperties2) \
    X(vkGetPhysicalDeviceFeatures2) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkEnumerateDeviceExtensionProperties) \
    X(vkCreateDevice) \
    X(vkGetDeviceProcAddr) \
    X(vkCreateWin32SurfaceKHR) \
    X(vkDestroySurfaceKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceImageFormatProperties)
#define RSX_VK_DEVICE_FNS(X) \
    X(vkDestroyDevice) \
    X(vkGetDeviceQueue) \
    X(vkDeviceWaitIdle) \
    X(vkCreateSwapchainKHR) \
    X(vkDestroySwapchainKHR) \
    X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) \
    X(vkQueuePresentKHR) \
    X(vkQueueSubmit2) \
    X(vkCreateSemaphore) \
    X(vkDestroySemaphore) \
    X(vkCreateFence) \
    X(vkDestroyFence) \
    X(vkWaitForFences) \
    X(vkResetFences) \
    X(vkCreateCommandPool) \
    X(vkDestroyCommandPool) \
    X(vkResetCommandPool) \
    X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) \
    X(vkCmdPipelineBarrier2) \
    X(vkCmdClearColorImage) \
    X(vkCmdCopyImageToBuffer) \
    X(vkCreateBuffer) \
    X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) \
    X(vkAllocateMemory) \
    X(vkFreeMemory) \
    X(vkBindBufferMemory) \
    X(vkMapMemory) \
    X(vkFlushMappedMemoryRanges) \
    X(vkInvalidateMappedMemoryRanges) \
    X(vkCmdCopyBuffer) \
    X(vkCreateImage) \
    X(vkDestroyImage) \
    X(vkGetImageMemoryRequirements2) \
    X(vkBindImageMemory) \
    X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyImage) \
    X(vkCreateShaderModule) \
    X(vkDestroyShaderModule) \
    X(vkCreateImageView) \
    X(vkDestroyImageView) \
    X(vkCreateSampler) \
    X(vkDestroySampler) \
    X(vkCreateDescriptorSetLayout) \
    X(vkDestroyDescriptorSetLayout) \
    X(vkCreatePipelineLayout) \
    X(vkDestroyPipelineLayout) \
    X(vkCreateDescriptorPool) \
    X(vkDestroyDescriptorPool) \
    X(vkResetDescriptorPool) \
    X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdPushConstants) \
    X(vkCreatePipelineCache) \
    X(vkDestroyPipelineCache) \
    X(vkGetPipelineCacheData) \
    X(vkCreateGraphicsPipelines) \
    X(vkCreateComputePipelines) \
    X(vkDestroyPipeline) \
    X(vkCmdBindPipeline) \
    X(vkCmdBeginRendering) \
    X(vkCmdEndRendering) \
    X(vkCmdSetViewport) \
    X(vkCmdSetScissor) \
    X(vkCmdSetStencilReference) \
    X(vkCmdSetBlendConstants) \
    X(vkCmdSetDepthBounds) \
    X(vkWaitSemaphores) \
    X(vkGetSemaphoreCounterValue) \
    X(vkCmdFillBuffer) \
    X(vkCmdClearDepthStencilImage) \
    X(vkCmdBindVertexBuffers2) \
    X(vkCmdBindIndexBuffer) \
    X(vkCmdClearAttachments) \
    X(vkCmdBlitImage) \
    X(vkCmdDrawIndexed) \
    X(vkCmdDispatch) \
    X(vkCreateQueryPool) \
    X(vkDestroyQueryPool) \
    X(vkCmdResetQueryPool) \
    X(vkCmdBeginQuery) \
    X(vkCmdEndQuery) \
    X(vkCmdWriteTimestamp2) \
    X(vkCmdCopyQueryPoolResults) \
    X(vkCmdDraw)

typedef struct rsx_vk_fns {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
#define RSX_VK_MEMBER(name) PFN_##name name;
    RSX_VK_GLOBAL_FNS(RSX_VK_MEMBER)
    RSX_VK_INSTANCE_FNS(RSX_VK_MEMBER)
    RSX_VK_DEVICE_FNS(RSX_VK_MEMBER)
#undef RSX_VK_MEMBER
    /* Only loaded when validation is on. */
    PFN_vkCreateDebugUtilsMessengerEXT  vkCreateDebugUtilsMessengerEXT;
    PFN_vkDestroyDebugUtilsMessengerEXT vkDestroyDebugUtilsMessengerEXT;
} rsx_vk_fns;

typedef struct rsx_vk_device {
    HMODULE                    loader;
    rsx_vk_fns                 fn;
    VkInstance                 instance;
    VkDebugUtilsMessengerEXT   messenger;
    int                        validation;        /* the validation layer is on */
    volatile LONG              validation_errors; /* count of validation error callbacks */
    VkSurfaceKHR               surface;
    VkPhysicalDevice           physical;
    VkPhysicalDeviceProperties props;
    VkDevice                   device;
    VkQueue                    queue;         /* graphics, compute and present */
    uint32_t                   queue_family;
    int                        has_null_descriptor;        /* VK_EXT_robustness2 nullDescriptor */
    int                        has_custom_border_color;    /* VK_EXT_custom_border_color + withoutFormat */
    uint32_t                   max_custom_border_samplers;
    int                        has_mirror_clamp_to_edge;   /* Vulkan 1.2 samplerMirrorClampToEdge */
    int                        has_anisotropy;             /* core samplerAnisotropy */
    int                        has_depth_bounds;           /* core depthBounds */
    int                        has_precise_occlusion;      /* core occlusionQueryPrecise */
} rsx_vk_device;

/* Starts Vulkan 1.3 for an existing window (hwnd is an HWND). Returns 0 on
 * success. On failure the reason is on stderr, everything is released and -1 is
 * returned. The caller keeps the window alive until after the shutdown. */
int  rsx_vk_device_init(rsx_vk_device* vk, void* hwnd);
/* The surface was lost: a new one for the same window. The swap chain of the old
 * one must be gone and the device idle. 0 on success. */
int  rsx_vk_device_new_surface(rsx_vk_device* vk, void* hwnd);

/* Waits for the device, then releases everything. Safe on a zeroed or already
 * shut down context. Objects made from the device must be destroyed first. */
void rsx_vk_device_shutdown(rsx_vk_device* vk);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_VK_DEVICE_H */
