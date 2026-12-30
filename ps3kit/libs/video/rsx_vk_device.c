/*
 * ps3recomp - Windows live renderer on Vulkan. See rsx_vk_device.h.
 *
 * The file, in order: messages, loader, instance and validation, choice of
 * graphics card, device and queue, public entry points.
 */
#include "rsx_vk_device.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_LOG(...) fprintf(stderr, "[vulkan] " __VA_ARGS__)

#define VK_VALIDATION_LAYER "VK_LAYER_KHRONOS_validation"

/* ---------------------------------------------------------------------------
 * Messages
 * -------------------------------------------------------------------------*/

/* The id carries the VUID; newer layers no longer repeat it in the text. */
static VKAPI_ATTR VkBool32 VKAPI_CALL vk_on_message(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT types,
    const VkDebugUtilsMessengerCallbackDataEXT* data, void* user)
{
    (void)types;
    if (user && (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT))
        InterlockedIncrement(&((rsx_vk_device*)user)->validation_errors);
    VK_LOG("validation %s: %s: %s\n",
           (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ? "error" : "warning",
           data->pMessageIdName ? data->pMessageIdName : "(no id)",
           data->pMessage ? data->pMessage : "");
    fflush(stderr);
    return VK_FALSE;
}

static VkDebugUtilsMessengerCreateInfoEXT vk_messenger_info(rsx_vk_device* vk)
{
    VkDebugUtilsMessengerCreateInfoEXT ci = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
        .pfnUserCallback = vk_on_message,
        .pUserData = vk,
    };
    return ci;
}

/* ---------------------------------------------------------------------------
 * Loader
 * -------------------------------------------------------------------------*/
static int vk_load_loader(rsx_vk_device* vk)
{
    vk->loader = LoadLibraryExW(L"vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!vk->loader) {
        VK_LOG("cannot start: vulkan-1.dll was not found (error %lu). "
               "Install or update the graphics driver.\n", GetLastError());
        return -1;
    }
    vk->fn.vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void*)
        GetProcAddress(vk->loader, "vkGetInstanceProcAddr");
    if (!vk->fn.vkGetInstanceProcAddr) {
        VK_LOG("cannot start: vulkan-1.dll has no vkGetInstanceProcAddr\n");
        return -1;
    }

#define LOAD_GLOBAL(name) \
    vk->fn.name = (PFN_##name)vk->fn.vkGetInstanceProcAddr(NULL, #name); \
    if (!vk->fn.name) { VK_LOG("cannot start: the loader has no " #name "\n"); return -1; }
    RSX_VK_GLOBAL_FNS(LOAD_GLOBAL)
#undef LOAD_GLOBAL

    /* A Vulkan 1.0 loader does not have this function at all. */
    PFN_vkEnumerateInstanceVersion get_version = (PFN_vkEnumerateInstanceVersion)
        vk->fn.vkGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
    uint32_t version = VK_API_VERSION_1_0;
    if (get_version && get_version(&version) != VK_SUCCESS)
        version = VK_API_VERSION_1_0;
    if (version < VK_API_VERSION_1_3) {
        VK_LOG("cannot start: the Vulkan loader is version %u.%u, 1.3 is needed\n",
               VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version));
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Instance and validation
 * -------------------------------------------------------------------------*/

/* Extensions of a graphics card (pd set), or of the instance or one layer. */
static int vk_has_extension(const rsx_vk_device* vk, VkPhysicalDevice pd,
                            const char* layer, const char* name)
{
    VkExtensionProperties* list = NULL;
    uint32_t n;
    VkResult r;
    int found = 0;

    do {
        free(list);
        list = NULL;
        n = 0;
        r = pd ? vk->fn.vkEnumerateDeviceExtensionProperties(pd, layer, &n, NULL)
               : vk->fn.vkEnumerateInstanceExtensionProperties(layer, &n, NULL);
        if (r != VK_SUCCESS || n == 0)
            return 0;
        list = (VkExtensionProperties*)calloc(n, sizeof *list);
        if (!list)
            return 0;
        r = pd ? vk->fn.vkEnumerateDeviceExtensionProperties(pd, layer, &n, list)
               : vk->fn.vkEnumerateInstanceExtensionProperties(layer, &n, list);
    } while (r == VK_INCOMPLETE);

    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < n && !found; i++)
            found = strcmp(list[i].extensionName, name) == 0;
    free(list);
    return found;
}

static int vk_has_layer(const rsx_vk_device* vk, const char* name)
{
    VkLayerProperties* list = NULL;
    uint32_t n;
    VkResult r;
    int found = 0;

    do {
        free(list);
        list = NULL;
        n = 0;
        r = vk->fn.vkEnumerateInstanceLayerProperties(&n, NULL);
        if (r != VK_SUCCESS || n == 0)
            return 0;
        list = (VkLayerProperties*)calloc(n, sizeof *list);
        if (!list)
            return 0;
        r = vk->fn.vkEnumerateInstanceLayerProperties(&n, list);
    } while (r == VK_INCOMPLETE);

    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < n && !found; i++)
            found = strcmp(list[i].layerName, name) == 0;
    free(list);
    return found;
}

static int vk_want_validation(const rsx_vk_device* vk)
{
    /* Opt-in, so that speed tests run without it. The tests ask for it with the
     * loader's own VK_INSTANCE_LAYERS. */
    const char* v = getenv("RSX_VULKAN_VALIDATION");
    const char* env_layers = getenv("VK_INSTANCE_LAYERS");
    int on = (v && v[0]) ? strcmp(v, "0") != 0
                         : (env_layers && strstr(env_layers, VK_VALIDATION_LAYER));
    if (!on) {
        VK_LOG("validation: off\n");
        return 0;
    }
    if (!vk_has_layer(vk, VK_VALIDATION_LAYER)) {
        VK_LOG("validation: off, " VK_VALIDATION_LAYER " is not installed\n");
        return 0;
    }
    if (!vk_has_extension(vk, VK_NULL_HANDLE, NULL, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) &&
        !vk_has_extension(vk, VK_NULL_HANDLE, VK_VALIDATION_LAYER,
                          VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
        VK_LOG("validation: off, " VK_EXT_DEBUG_UTILS_EXTENSION_NAME " is missing\n");
        return 0;
    }
    return 1;
}

static int vk_create_instance(rsx_vk_device* vk)
{
    static const char* const layers[] = { VK_VALIDATION_LAYER };
    const char* exts[3] = { VK_KHR_SURFACE_EXTENSION_NAME,
                            VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
    uint32_t ext_count = 2;

    for (uint32_t i = 0; i < ext_count; i++)
        if (!vk_has_extension(vk, VK_NULL_HANDLE, NULL, exts[i])) {
            VK_LOG("cannot start: instance extension %s is missing\n", exts[i]);
            return -1;
        }

    vk->validation = vk_want_validation(vk);
    if (vk->validation)
        exts[ext_count++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;

    /* Chained to the instance too, so its own creation and destruction are
     * checked: the messenger object does not exist at those moments. */
    VkDebugUtilsMessengerCreateInfoEXT msg = vk_messenger_info(vk);
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "ps3recomp",
        .pEngineName = "ps3recomp",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pNext = vk->validation ? &msg : NULL,
        .pApplicationInfo = &app,
        .enabledLayerCount = vk->validation ? 1u : 0u,
        .ppEnabledLayerNames = layers,
        .enabledExtensionCount = ext_count,
        .ppEnabledExtensionNames = exts,
    };
    VkResult r = vk->fn.vkCreateInstance(&ci, NULL, &vk->instance);
    if (r != VK_SUCCESS) {
        vk->instance = VK_NULL_HANDLE;
        VK_LOG("cannot start: vkCreateInstance failed (VkResult %d)\n", (int)r);
        return -1;
    }

#define LOAD_INSTANCE(name) \
    vk->fn.name = (PFN_##name)vk->fn.vkGetInstanceProcAddr(vk->instance, #name); \
    if (!vk->fn.name) { VK_LOG("cannot start: the instance has no " #name "\n"); return -1; }
    RSX_VK_INSTANCE_FNS(LOAD_INSTANCE)
    if (vk->validation) {
        LOAD_INSTANCE(vkCreateDebugUtilsMessengerEXT)
        LOAD_INSTANCE(vkDestroyDebugUtilsMessengerEXT)
    }
#undef LOAD_INSTANCE

    if (vk->validation) {
        r = vk->fn.vkCreateDebugUtilsMessengerEXT(vk->instance, &msg, NULL, &vk->messenger);
        if (r != VK_SUCCESS) {
            vk->messenger = VK_NULL_HANDLE;
            VK_LOG("cannot start: the validation messenger failed (VkResult %d)\n", (int)r);
            return -1;
        }
        VK_LOG("validation: on\n");
    }
    return 0;
}

static int vk_create_surface(rsx_vk_device* vk, HWND hwnd)
{
    VkWin32SurfaceCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
        .hinstance = GetModuleHandleW(NULL),
        .hwnd = hwnd,
    };
    VkResult r = vk->fn.vkCreateWin32SurfaceKHR(vk->instance, &ci, NULL, &vk->surface);
    if (r != VK_SUCCESS) {
        vk->surface = VK_NULL_HANDLE;
        VK_LOG("cannot start: vkCreateWin32SurfaceKHR failed (VkResult %d)\n", (int)r);
        return -1;
    }
    return 0;
}

int rsx_vk_device_new_surface(rsx_vk_device* vk, void* hwnd)
{
    VkBool32 present = VK_FALSE;
    if (vk->surface)
        vk->fn.vkDestroySurfaceKHR(vk->instance, vk->surface, NULL);
    vk->surface = VK_NULL_HANDLE;
    if (vk_create_surface(vk, (HWND)hwnd))
        return -1;
    if (vk->fn.vkGetPhysicalDeviceSurfaceSupportKHR(vk->physical, vk->queue_family, vk->surface, &present) != VK_SUCCESS ||
        !present) {
        VK_LOG("the new window surface cannot be presented to\n");
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Choice of graphics card
 * -------------------------------------------------------------------------*/
static int vk_contains_nocase(const char* text, const char* part)
{
    size_t n = strlen(part);
    for (; *text; text++) {
        size_t i = 0;
        while (i < n && text[i] &&
               tolower((unsigned char)text[i]) == tolower((unsigned char)part[i]))
            i++;
        if (i == n)
            return 1;
    }
    return n == 0;
}

/* One family that draws, computes and presents to our surface. */
static int vk_find_queue_family(const rsx_vk_device* vk, VkPhysicalDevice pd, uint32_t* family)
{
    const VkQueueFlags need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    uint32_t n = 0;
    int found = 0;

    vk->fn.vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, NULL);
    if (n == 0)
        return 0;
    VkQueueFamilyProperties* list = (VkQueueFamilyProperties*)calloc(n, sizeof *list);
    if (!list)
        return 0;
    vk->fn.vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, list);
    for (uint32_t i = 0; i < n && !found; i++) {
        VkBool32 present = VK_FALSE;
        if (list[i].queueCount == 0 || (list[i].queueFlags & need) != need)
            continue;
        if (vk->fn.vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, vk->surface, &present) == VK_SUCCESS &&
            present) {
            *family = i;
            found = 1;
        }
    }
    free(list);
    return found;
}

/* NULL when the card can be used, otherwise the reason it cannot. */
static const char* vk_why_unusable(const rsx_vk_device* vk, VkPhysicalDevice pd,
                                   const VkPhysicalDeviceProperties* props, uint32_t* family)
{
    /* First: the 1.2 and 1.3 feature structs may not be passed to older ones. */
    if (props->apiVersion < VK_API_VERSION_1_3)
        return "its driver does not support Vulkan 1.3";
    if (!vk_has_extension(vk, pd, NULL, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
        return "it has no " VK_KHR_SWAPCHAIN_EXTENSION_NAME;

    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13 };
    VkPhysicalDeviceVulkan11Features f11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12 };
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11 };
    vk->fn.vkGetPhysicalDeviceFeatures2(pd, &f2);
    if (!f11.shaderDrawParameters || !f12.timelineSemaphore || !f12.scalarBlockLayout ||
        !f13.synchronization2 || !f13.dynamicRendering)
        return "it lacks shaderDrawParameters, timeline semaphores, scalar block layout, synchronization2 or dynamic rendering";
    if (!f2.features.depthClamp || !f2.features.shaderStorageImageExtendedFormats)
        return "it lacks depth clamp or the extended storage image formats";
    if (!f2.features.independentBlend || !f2.features.shaderSampledImageArrayDynamicIndexing)
        return "it lacks independent blending or dynamic indexing of textures";   /* the ubershader twins */

    if (!vk_find_queue_family(vk, pd, family))
        return "it has no graphics queue that can present to the window";
    return NULL;
}

static int vk_type_rank(VkPhysicalDeviceType type)
{
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return 3;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 2;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return 1;
    default:                                     return 0;
    }
}

static int vk_pick_physical(rsx_vk_device* vk)
{
    const char* want = getenv("RSX_VULKAN_GPU");
    VkPhysicalDevice* list = NULL;
    uint32_t n;
    VkResult r;
    int best = -1;

    if (want && !want[0])
        want = NULL;

    do {
        free(list);
        list = NULL;
        n = 0;
        r = vk->fn.vkEnumeratePhysicalDevices(vk->instance, &n, NULL);
        if (r != VK_SUCCESS || n == 0)
            break;
        list = (VkPhysicalDevice*)calloc(n, sizeof *list);
        if (!list) {
            VK_LOG("cannot start: out of memory\n");
            return -1;
        }
        r = vk->fn.vkEnumeratePhysicalDevices(vk->instance, &n, list);
    } while (r == VK_INCOMPLETE);
    if (r != VK_SUCCESS || n == 0) {
        VK_LOG("cannot start: no Vulkan graphics card found (VkResult %d)\n", (int)r);
        free(list);
        return -1;
    }

    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties props;
        uint32_t family = 0;
        vk->fn.vkGetPhysicalDeviceProperties(list[i], &props);
        const char* why = vk_why_unusable(vk, list[i], &props, &family);
        VK_LOG("found: %s (Vulkan %u.%u.%u)%s%s\n", props.deviceName,
               VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
               VK_API_VERSION_PATCH(props.apiVersion),
               why ? ", cannot be used: " : "", why ? why : "");
        if (why || (want && !vk_contains_nocase(props.deviceName, want)))
            continue;
        if (vk_type_rank(props.deviceType) > best) {
            best = vk_type_rank(props.deviceType);
            vk->physical = list[i];
            vk->props = props;
            vk->queue_family = family;
        }
    }
    free(list);

    if (best < 0) {
        if (want)
            VK_LOG("cannot start: no usable graphics card has \"%s\" in its name "
                   "(RSX_VULKAN_GPU)\n", want);
        else
            VK_LOG("cannot start: no graphics card can be used\n");
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Device and queue
 * -------------------------------------------------------------------------*/
static int vk_create_device(rsx_vk_device* vk)
{
    const int ext_rob2 = vk_has_extension(vk, vk->physical, NULL, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
    const int ext_cbc  = vk_has_extension(vk, vk->physical, NULL, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);

    VkPhysicalDeviceCustomBorderColorFeaturesEXT q_cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT };
    VkPhysicalDeviceRobustness2FeaturesEXT q_rob2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT };
    VkPhysicalDeviceVulkan13Features q13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features q12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &q13 };
    VkPhysicalDeviceVulkan11Features q11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &q12 };
    VkPhysicalDeviceFeatures2 q2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q11 };
    void** q_tail = &q13.pNext;
    if (ext_rob2) { *q_tail = &q_rob2; q_tail = &q_rob2.pNext; }
    if (ext_cbc)  { *q_tail = &q_cbc;  q_tail = &q_cbc.pNext;  }
    vk->fn.vkGetPhysicalDeviceFeatures2(vk->physical, &q2);

    vk->has_anisotropy           = q2.features.samplerAnisotropy == VK_TRUE;
    vk->has_depth_bounds         = q2.features.depthBounds == VK_TRUE;
    vk->has_precise_occlusion    = q2.features.occlusionQueryPrecise == VK_TRUE;
    vk->has_mirror_clamp_to_edge = q12.samplerMirrorClampToEdge == VK_TRUE;
    vk->has_null_descriptor      = ext_rob2 && q_rob2.nullDescriptor == VK_TRUE;
    vk->has_custom_border_color  = ext_cbc && q_cbc.customBorderColors == VK_TRUE &&
                                   q_cbc.customBorderColorWithoutFormat == VK_TRUE;
    if (vk->has_custom_border_color) {
        VkPhysicalDeviceCustomBorderColorPropertiesEXT p_cbc = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 p2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p_cbc };
        vk->fn.vkGetPhysicalDeviceProperties2(vk->physical, &p2);
        vk->max_custom_border_samplers = p_cbc.maxCustomBorderColorSamplers;
    }

    const char* exts[3];
    uint32_t ext_count = 0;
    exts[ext_count++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;

    VkPhysicalDeviceRobustness2FeaturesEXT e_rob2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
        .nullDescriptor = VK_TRUE,
    };
    VkPhysicalDeviceCustomBorderColorFeaturesEXT e_cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT,
        .customBorderColors = VK_TRUE,
        .customBorderColorWithoutFormat = VK_TRUE,
    };
    VkPhysicalDeviceFeatures core = {
        .samplerAnisotropy = vk->has_anisotropy ? VK_TRUE : VK_FALSE,
        .depthBounds = vk->has_depth_bounds ? VK_TRUE : VK_FALSE,
        .occlusionQueryPrecise = vk->has_precise_occlusion ? VK_TRUE : VK_FALSE,
        .depthClamp = VK_TRUE,                          /* DepthClipEnable = FALSE */
        .shaderStorageImageExtendedFormats = VK_TRUE,   /* the rg16f storage image */
        .independentBlend = VK_TRUE,                    /* a write mask per target */
        .shaderSampledImageArrayDynamicIndexing = VK_TRUE,   /* the ubershader: textures and samplers by unit number */
    };
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = vk->queue_family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .synchronization2 = VK_TRUE,
        .dynamicRendering = VK_TRUE,
    };
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &f13,
        .samplerMirrorClampToEdge = vk->has_mirror_clamp_to_edge ? VK_TRUE : VK_FALSE,
        .timelineSemaphore = VK_TRUE,
        .scalarBlockLayout = VK_TRUE,
    };
    VkPhysicalDeviceVulkan11Features f11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &f12,
        .shaderDrawParameters = VK_TRUE,
    };
    void** e_tail = &f13.pNext;
    if (vk->has_null_descriptor) {
        exts[ext_count++] = VK_EXT_ROBUSTNESS_2_EXTENSION_NAME;
        *e_tail = &e_rob2;
        e_tail = &e_rob2.pNext;
    }
    if (vk->has_custom_border_color) {
        exts[ext_count++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
        *e_tail = &e_cbc;
        e_tail = &e_cbc.pNext;
    }
    VkDeviceCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &f11,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = ext_count,
        .ppEnabledExtensionNames = exts,
        .pEnabledFeatures = &core,
    };
    VkResult r = vk->fn.vkCreateDevice(vk->physical, &ci, NULL, &vk->device);
    if (r != VK_SUCCESS) {
        vk->device = VK_NULL_HANDLE;
        VK_LOG("cannot start: vkCreateDevice failed on %s (VkResult %d)\n",
               vk->props.deviceName, (int)r);
        return -1;
    }

#define LOAD_DEVICE(name) \
    vk->fn.name = (PFN_##name)vk->fn.vkGetDeviceProcAddr(vk->device, #name); \
    if (!vk->fn.name) { VK_LOG("cannot start: the device has no " #name "\n"); return -1; }
    RSX_VK_DEVICE_FNS(LOAD_DEVICE)
#undef LOAD_DEVICE

    vk->fn.vkGetDeviceQueue(vk->device, vk->queue_family, 0, &vk->queue);
    VK_LOG("features: nullDescriptor=%d customBorder=%d(max=%u) mirrorClamp=%d aniso=%d(max=%.0f) depthBounds=%d preciseOcclusion=%d maxPush=%u uboAlign=%u ssboAlign=%u\n",
           vk->has_null_descriptor, vk->has_custom_border_color, vk->max_custom_border_samplers,
           vk->has_mirror_clamp_to_edge, vk->has_anisotropy,
           (double)vk->props.limits.maxSamplerAnisotropy, vk->has_depth_bounds, vk->has_precise_occlusion,
           vk->props.limits.maxPushConstantsSize,
           (unsigned)vk->props.limits.minUniformBufferOffsetAlignment,
           (unsigned)vk->props.limits.minStorageBufferOffsetAlignment);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Public entry points
 * -------------------------------------------------------------------------*/
int rsx_vk_device_init(rsx_vk_device* vk, void* hwnd)
{
    if (!vk)
        return -1;
    memset(vk, 0, sizeof *vk);
    if (!hwnd) {
        VK_LOG("cannot start: there is no window\n");
        return -1;
    }
    if (vk_load_loader(vk) || vk_create_instance(vk) || vk_create_surface(vk, (HWND)hwnd) ||
        vk_pick_physical(vk) || vk_create_device(vk)) {
        rsx_vk_device_shutdown(vk);
        fflush(stderr);
        return -1;
    }
    /* The tests read this line: the name and nothing after it. */
    VK_LOG("device: %s\n", vk->props.deviceName);
    fflush(stderr);
    return 0;
}

void rsx_vk_device_shutdown(rsx_vk_device* vk)
{
    if (!vk)
        return;
    /* The pointers can be missing when init stopped halfway. */
    if (vk->device) {
        if (vk->fn.vkDeviceWaitIdle)
            vk->fn.vkDeviceWaitIdle(vk->device);
        if (vk->fn.vkDestroyDevice)
            vk->fn.vkDestroyDevice(vk->device, NULL);
    }
    if (vk->surface && vk->fn.vkDestroySurfaceKHR)
        vk->fn.vkDestroySurfaceKHR(vk->instance, vk->surface, NULL);
    if (vk->messenger && vk->fn.vkDestroyDebugUtilsMessengerEXT)
        vk->fn.vkDestroyDebugUtilsMessengerEXT(vk->instance, vk->messenger, NULL);
    if (vk->instance && vk->fn.vkDestroyInstance)
        vk->fn.vkDestroyInstance(vk->instance, NULL);
    if (vk->loader)
        FreeLibrary(vk->loader);
    memset(vk, 0, sizeof *vk);
}
