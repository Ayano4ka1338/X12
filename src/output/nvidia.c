#include "nvidia.h"
#include "damage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if X12_VULKAN
#include <vulkan/vulkan.h>

struct x12_upload {
    VkBuffer buffer;
    VkDeviceMemory memory;
};

struct display_image {
    VkSemaphore uploaded;
    pixman_region32_t dirty;
    bool initialized;
};

struct x12_nvidia {
    struct x12_modes *modes;
    VkInstance instance;
    VkPhysicalDevice gpu;
    VkSurfaceKHR surface;
    VkDevice device;
    VkQueue queue, present_queue;
    VkSwapchainKHR chain;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkBuffer staging;
    VkDeviceMemory memory;
    void *mapped;
    VkFence ready;
    VkSemaphore acquired;
    struct display_image *state;
    bool in_flight, staging_stale;
    VkDeviceSize alignment;
    PFN_vkGetMemoryHostPointerPropertiesEXT host_properties;
    VkExtent2D extent;
    uint32_t count;
    VkImage *images;
};

static bool check(VkResult result, const char *call)
{
    if (result == VK_SUCCESS)
        return true;
    fprintf(stderr, "x12: %s failed (VkResult %d)\n", call, result);
    return false;
}

#define TRY(call) do { if (!check((call), #call)) return false; } while (0)

void x12_nvidia_close(struct x12_nvidia *nv)
{
    if (!nv)
        return;
    if (nv->device) {
        VkDevice d = nv->device;
        vkDeviceWaitIdle(d);
        vkDestroySemaphore(d, nv->acquired, NULL);
        if (nv->state) {
            for (uint32_t i = 0; i < nv->count; i++) {
                pixman_region32_fini(&nv->state[i].dirty);
                vkDestroySemaphore(d, nv->state[i].uploaded, NULL);
            }
        }
        vkDestroyFence(d, nv->ready, NULL);
        vkDestroyCommandPool(d, nv->pool, NULL);
        if (nv->mapped)
            vkUnmapMemory(d, nv->memory);
        vkDestroyBuffer(d, nv->staging, NULL);
        vkFreeMemory(d, nv->memory, NULL);
        vkDestroySwapchainKHR(d, nv->chain, NULL);
        vkDestroyDevice(d, NULL);
    }
    if (nv->surface)
        vkDestroySurfaceKHR(nv->instance, nv->surface, NULL);
    if (nv->instance)
        vkDestroyInstance(nv->instance, NULL);
    free(nv->state);
    free(nv->images);
    free(nv);
}

static bool display_surface(struct x12_nvidia *nv, VkDisplayPropertiesKHR display)
{
    VkPhysicalDevice gpu = nv->gpu;
    VkDisplayModePropertiesKHR modes[256];
    uint32_t n = 256;
    TRY(vkGetDisplayModePropertiesKHR(gpu, display.display, &n, modes));
    if (!n || !(display.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR))
        return false;
    struct x12_modes *list = nv->modes;
    char name[64] = "X12-1";
    const char *port = display.displayName ? strrchr(display.displayName, '(') : NULL;
    if (port && strchr(port, ')'))
        sscanf(port, "(%63[A-Za-z0-9._-]", name);
    if (list->count && strcmp(list->name, name))
        return false;

    VkDisplayModePropertiesKHR *mode = NULL;
    for (uint32_t j = 0; j < n; j++) {
        VkExtent2D size = modes[j].parameters.visibleRegion;
        struct x12_mode candidate = {size.width, size.height, modes[j].parameters.refreshRate};
        if (list->count) {
            if (x12_mode_equal(candidate, list->items[list->current])) {
                mode = &modes[j];
                break;
            }
        } else if (candidate.refresh && (!mode ||
                   (size.width == display.physicalResolution.width &&
                    size.height == display.physicalResolution.height &&
                    (mode->parameters.visibleRegion.width != size.width ||
                     mode->parameters.visibleRegion.height != size.height ||
                     candidate.refresh > mode->parameters.refreshRate)))) {
            mode = &modes[j];
        }
    }
    if (!mode)
        return false;
    VkDisplayPlanePropertiesKHR planes[64];
    uint32_t count = 64;
    TRY(vkGetPhysicalDeviceDisplayPlanePropertiesKHR(gpu, &count, planes));
    for (uint32_t i = 0; i < count; i++) {
        if (planes[i].currentDisplay && planes[i].currentDisplay != display.display)
            continue;
        VkDisplayKHR supported[64];
        uint32_t num = 64;
        TRY(vkGetDisplayPlaneSupportedDisplaysKHR(gpu, i, &num, supported));
        bool found = false;
        for (uint32_t j = 0; j < num; j++)
            found |= supported[j] == display.display;
        if (!found)
            continue;
        VkDisplayPlaneCapabilitiesKHR caps;
        TRY(vkGetDisplayPlaneCapabilitiesKHR(gpu, mode->displayMode, i, &caps));
        if (!(caps.supportedAlpha & VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR))
            continue;
        nv->extent = mode->parameters.visibleRegion;
        VkDisplaySurfaceCreateInfoKHR info = {
            .sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR,
            .displayMode = mode->displayMode, .planeIndex = i,
            .planeStackIndex = planes[i].currentStackIndex,
            .transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
            .alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR,
            .imageExtent = nv->extent,
        };
        TRY(vkCreateDisplayPlaneSurfaceKHR(nv->instance, &info, NULL, &nv->surface));
        if (!list->count) {
            snprintf(list->name, sizeof(list->name), "%s", name);
            x12_mode_add(list, (struct x12_mode){nv->extent.width, nv->extent.height,
                                                  mode->parameters.refreshRate});
            for (uint32_t j = 0; j < n; j++) {
                VkExtent2D size = modes[j].parameters.visibleRegion;
                if (vkGetDisplayPlaneCapabilitiesKHR(gpu, modes[j].displayMode, i, &caps) == VK_SUCCESS &&
                    (caps.supportedAlpha & VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR))
                    x12_mode_add(list, (struct x12_mode){size.width, size.height,
                                                         modes[j].parameters.refreshRate});
            }
        }
        fprintf(stderr, "X12 NVIDIA: %s, %ux%u @ %.3f Hz, plane %u\n",
            display.displayName ? display.displayName : "display", nv->extent.width,
            nv->extent.height, mode->parameters.refreshRate / 1000.0, i);
        return true;
    }
    return false;
}

static bool host_import_available(struct x12_nvidia *nv)
{
    uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(nv->gpu, NULL, &count, NULL) != VK_SUCCESS)
        return false;
    VkExtensionProperties *extensions = calloc(count, sizeof(*extensions));
    if (!extensions) return false;
    bool supported = false;
    if (vkEnumerateDeviceExtensionProperties(nv->gpu, NULL, &count, extensions) == VK_SUCCESS) {
        for (uint32_t i = 0; i < count; ++i)
            if (!strcmp(extensions[i].extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME))
                supported = true;
    }
    free(extensions);
    if (!supported) return false;

    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
    };
    VkPhysicalDeviceProperties2 props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &host,
    };
    vkGetPhysicalDeviceProperties2(nv->gpu, &props);
    nv->alignment = host.minImportedHostPointerAlignment;
    VkPhysicalDeviceExternalBufferInfo info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    VkExternalBufferProperties buffer = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    vkGetPhysicalDeviceExternalBufferProperties(nv->gpu, &info, &buffer);
    VkExternalMemoryFeatureFlags flags = buffer.externalMemoryProperties.externalMemoryFeatures;
    return nv->alignment && (flags & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) &&
        !(flags & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT);
}

void x12_nvidia_unimport(struct x12_nvidia *nv, struct x12_upload *upload)
{
    if (!upload) return;
    vkDestroyBuffer(nv->device, upload->buffer, NULL);
    vkFreeMemory(nv->device, upload->memory, NULL);
    free(upload);
}

struct x12_upload *x12_nvidia_import(struct x12_nvidia *nv, void *data, size_t bytes)
{
    if (!nv || !nv->host_properties || (uintptr_t)data % nv->alignment ||
        bytes % nv->alignment || bytes != (size_t)nv->extent.width * nv->extent.height * 4)
        return NULL;
    VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    VkBufferCreateInfo buffer = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &external,
        .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
    };
    struct x12_upload *upload = calloc(1, sizeof(*upload));
    if (!upload) return NULL;
    if (vkCreateBuffer(nv->device, &buffer, NULL, &upload->buffer) != VK_SUCCESS) {
        free(upload);
        return NULL;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(nv->device, upload->buffer, &req);
    VkMemoryHostPointerPropertiesEXT host = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
    };
    if (req.size > bytes || nv->host_properties(nv->device, external.handleTypes, data, &host)
            != VK_SUCCESS) goto fail;
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(nv->gpu, &memory);
    VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & host.memoryTypeBits & (1u << i)) ||
            (memory.memoryTypes[i].propertyFlags & coherent) != coherent) continue;
        VkImportMemoryHostPointerInfoEXT pointer = {
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
            .handleType = external.handleTypes, .pHostPointer = data,
        };
        VkMemoryAllocateInfo alloc = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &pointer,
            .allocationSize = bytes, .memoryTypeIndex = i,
        };
        VkDeviceMemory allocation;
        if (vkAllocateMemory(nv->device, &alloc, NULL, &allocation) != VK_SUCCESS) continue;
        upload->memory = allocation;
        if (vkBindBufferMemory(nv->device, upload->buffer, allocation, 0) == VK_SUCCESS)
            return upload;
        break;
    }
fail:
    x12_nvidia_unimport(nv, upload);
    return NULL;
}

static bool find_display(struct x12_nvidia *nv)
{
    const char *extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME};
    PFN_vkEnumerateInstanceVersion version = (PFN_vkEnumerateInstanceVersion)
        vkGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
    uint32_t api = VK_API_VERSION_1_0;
    if (version && version(&api) != VK_SUCCESS) api = VK_API_VERSION_1_0;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .apiVersion = api >= VK_API_VERSION_1_1 ?
                                           VK_API_VERSION_1_1 : VK_API_VERSION_1_0};
    VkInstanceCreateInfo info = {
        .pApplicationInfo = &app,
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .enabledExtensionCount = 2, .ppEnabledExtensionNames = extensions,
    };
    TRY(vkCreateInstance(&info, NULL, &nv->instance));
    VkPhysicalDevice devices[32];
    uint32_t count = 32;
    TRY(vkEnumeratePhysicalDevices(nv->instance, &count, devices));
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(devices[i], &props);
        if (props.vendorID != 0x10de)
            continue;
        nv->gpu = devices[i];
        VkDisplayPropertiesKHR displays[64];
        uint32_t n = 64;
        TRY(vkGetPhysicalDeviceDisplayPropertiesKHR(nv->gpu, &n, displays));
        for (uint32_t j = 0; j < n; j++)
            if (display_surface(nv, displays[j]))
                return true;
    }
    fputs("x12: no NVIDIA VK_KHR_display output available\n", stderr);
    return false;
}

static bool prepare_upload(struct x12_nvidia *nv, uint32_t family)
{
    VkDevice d = nv->device;
    VkCommandPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family,
    };
    TRY(vkCreateCommandPool(d, &pool, NULL, &nv->pool));
    VkCommandBufferAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = nv->pool, .commandBufferCount = 1,
    };
    TRY(vkAllocateCommandBuffers(d, &alloc, &nv->cmd));
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    TRY(vkCreateFence(d, &fence, NULL, &nv->ready));
    VkBufferCreateInfo buffer = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)nv->extent.width * nv->extent.height * 4,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
    };
    TRY(vkCreateBuffer(d, &buffer, NULL, &nv->staging));
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties memory;
    vkGetBufferMemoryRequirements(d, nv->staging, &req);
    vkGetPhysicalDeviceMemoryProperties(nv->gpu, &memory);
    VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
        if (!(req.memoryTypeBits & (1u << i)) ||
            (memory.memoryTypes[i].propertyFlags & flags) != flags)
            continue;
        VkMemoryAllocateInfo mem = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = req.size, .memoryTypeIndex = i,
        };
        TRY(vkAllocateMemory(d, &mem, NULL, &nv->memory));
        TRY(vkBindBufferMemory(d, nv->staging, nv->memory, 0));
        TRY(vkMapMemory(d, nv->memory, 0, buffer.size, 0, &nv->mapped));
        return true;
    }
    return false;
}

static bool prepare_images(struct x12_nvidia *nv)
{
    TRY(vkGetSwapchainImagesKHR(nv->device, nv->chain, &nv->count, NULL));
    nv->images = calloc(nv->count, sizeof(*nv->images));
    if (!nv->images)
        return false;
    TRY(vkGetSwapchainImagesKHR(nv->device, nv->chain, &nv->count, nv->images));
    /* Presentation can still be waiting after the upload fence signals.
     * Reacquiring that same image makes its semaphore safe to reuse. */
    nv->state = calloc(nv->count, sizeof(*nv->state));
    if (!nv->state) return false;
    for (uint32_t i = 0; i < nv->count; ++i)
        pixman_region32_init(&nv->state[i].dirty);
    VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    TRY(vkCreateSemaphore(nv->device, &info, NULL, &nv->acquired));
    for (uint32_t i = 0; i < nv->count; i++)
        TRY(vkCreateSemaphore(nv->device, &info, NULL, &nv->state[i].uploaded));
    return true;
}

/* A transfer-only queue can upload frames while the graphics engine
 * renders. Partial copies need pixel granularity on every axis. */
static uint32_t upload_family(const VkQueueFamilyProperties *queues,
                              uint32_t count, uint32_t graphics)
{
    for (uint32_t i = 0; i < count; ++i) {
        VkQueueFlags flags = queues[i].queueFlags;
        VkExtent3D unit = queues[i].minImageTransferGranularity;
        if ((flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))
                == VK_QUEUE_TRANSFER_BIT && unit.width == 1 && unit.height == 1 && unit.depth == 1)
            return i;
    }
    return graphics;
}

static VkResult create_chain(struct x12_nvidia *nv, VkSwapchainCreateInfoKHR chain,
                             uint32_t minimum)
{
    VkSwapchainKHR handle;
    VkResult result = vkCreateSwapchainKHR(nv->device, &chain, NULL, &handle);
    if (result != VK_SUCCESS && chain.presentMode == VK_PRESENT_MODE_MAILBOX_KHR) {
        chain.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        chain.minImageCount = minimum;
        result = vkCreateSwapchainKHR(nv->device, &chain, NULL, &handle);
    }
    if (result == VK_SUCCESS) nv->chain = handle;
    return result;
}

static bool initialize(struct x12_nvidia *nv, bool probe)
{
    if (!find_display(nv))
        return false;
    VkPhysicalDevice gpu = nv->gpu;
    VkSurfaceCapabilitiesKHR caps;
    TRY(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, nv->surface, &caps));
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        !(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
        fputs("x12: display lacks opaque transfer destinations\n", stderr);
        return false;
    }
    VkSurfaceFormatKHR formats[128];
    uint32_t count = 128;
    TRY(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, nv->surface, &count, formats));
    uint32_t format = 0;
    while (format < count && formats[format].format != VK_FORMAT_B8G8R8A8_UNORM &&
           formats[format].format != VK_FORMAT_B8G8R8A8_SRGB)
        format++;
    if (format == count) {
        fputs("x12: no BGRA display format\n", stderr);
        return false;
    }
    VkQueueFamilyProperties queues[64];
    count = 64;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, queues);
    uint32_t family;
    for (family = 0; family < count; family++) {
        VkBool32 supported;
        TRY(vkGetPhysicalDeviceSurfaceSupportKHR(gpu, family, nv->surface, &supported));
        if (supported && (queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            break;
    }
    if (family == count)
        return false;
    float priority = 1;
    uint32_t families[] = {family, upload_family(queues, count, family)};
    VkDeviceQueueCreateInfo requests[2];
    for (unsigned i = 0; i < 2; ++i) {
        requests[i] = (VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = families[i], .queueCount = 1, .pQueuePriorities = &priority,
        };
    }
    const char *extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME,
                                VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME};
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(gpu, &props);
    bool host = props.apiVersion >= VK_API_VERSION_1_1 &&
        vkGetInstanceProcAddr(nv->instance, "vkGetPhysicalDeviceExternalBufferProperties") &&
        host_import_available(nv);
    VkDeviceCreateInfo device = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = families[1] == family ? 1 : 2, .pQueueCreateInfos = requests,
        .enabledExtensionCount = host ? 2 : 1, .ppEnabledExtensionNames = extensions,
    };
    VkResult result = vkCreateDevice(gpu, &device, NULL, &nv->device);
    if (result != VK_SUCCESS && device.queueCreateInfoCount == 2) {
        families[1] = family;
        device.queueCreateInfoCount = 1;
        result = vkCreateDevice(gpu, &device, NULL, &nv->device);
    }
    if (result != VK_SUCCESS && host) {
        device.enabledExtensionCount = 1;
        result = vkCreateDevice(gpu, &device, NULL, &nv->device);
    }
    if (!check(result, "vkCreateDevice")) {
        nv->device = VK_NULL_HANDLE;
        return false;
    }
    if (device.enabledExtensionCount == 2)
        nv->host_properties = (PFN_vkGetMemoryHostPointerPropertiesEXT)
            vkGetDeviceProcAddr(nv->device, "vkGetMemoryHostPointerPropertiesEXT");
    vkGetDeviceQueue(nv->device, family, 0, &nv->present_queue);
    /* Creating a display swapchain can take ownership of the monitor. */
    if (probe) return prepare_upload(nv, families[1]);
    VkSwapchainCreateInfoKHR chain = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = nv->surface, .minImageCount = caps.minImageCount,
        .imageFormat = formats[format].format, .imageColorSpace = formats[format].colorSpace,
        .imageExtent = nv->extent, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        /* Unchanged pixels must survive presentation and reacquisition. */
        .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_FALSE,
    };
    /* Prefer replacing a queued frame over building up a FIFO of old input. */
    uint32_t mode_count = 0;
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(gpu, nv->surface, &mode_count, NULL)
            == VK_SUCCESS && mode_count) {
        VkPresentModeKHR *modes = calloc(mode_count, sizeof(*modes));
        if (modes && vkGetPhysicalDeviceSurfacePresentModesKHR(gpu, nv->surface,
                &mode_count, modes) == VK_SUCCESS) {
            for (uint32_t i = 0; i < mode_count; ++i)
                if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR)
                    chain.presentMode = modes[i];
        }
        free(modes);
    }
    if (chain.presentMode == VK_PRESENT_MODE_MAILBOX_KHR &&
        (!caps.maxImageCount || chain.minImageCount < caps.maxImageCount))
        chain.minImageCount++;
    if (families[1] != family) {
        chain.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        chain.queueFamilyIndexCount = 2;
        chain.pQueueFamilyIndices = families;
    }
    result = create_chain(nv, chain, caps.minImageCount);
    if (result != VK_SUCCESS && families[1] != family) {
        families[1] = family;
        chain.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        chain.queueFamilyIndexCount = 0;
        chain.pQueueFamilyIndices = NULL;
        result = create_chain(nv, chain, caps.minImageCount);
    }
    if (!check(result, "vkCreateSwapchainKHR")) return false;
    fprintf(stderr, "X12 NVIDIA: upload queue family %u, presentation family %u\n",
            families[1], family);
    vkGetDeviceQueue(nv->device, families[1], 0, &nv->queue);
    return prepare_upload(nv, families[1]) && prepare_images(nv);
}

struct x12_nvidia *x12_nvidia_open(bool probe, struct x12_modes *modes)
{
    struct x12_nvidia *nv = calloc(1, sizeof(*nv));
    if (!nv)
        return NULL;
    nv->modes = modes;
    if (!initialize(nv, probe)) {
        x12_nvidia_close(nv);
        return NULL;
    }

    return nv;
}

static bool finish_upload(struct x12_nvidia *nv)
{
    if (!nv->in_flight) return true;
    TRY(vkWaitForFences(nv->device, 1, &nv->ready, VK_TRUE, UINT64_MAX));
    TRY(vkResetFences(nv->device, 1, &nv->ready));
    nv->in_flight = false;
    return true;
}

static VkBuffer upload_source(struct x12_nvidia *nv, const void *pixels, size_t stride,
                              const pixman_region32_t *damage, const struct x12_upload *upload)
{
    /* Keep staging current even when image acquisition times out. */
    size_t row = (size_t)nv->extent.width * 4;
    if (upload) {
        nv->staging_stale = true;
        return upload->buffer;
    }
    if (nv->staging_stale) {
        for (uint32_t y = 0; y < nv->extent.height; ++y)
            memcpy((uint8_t *)nv->mapped + row * y, (const uint8_t *)pixels + stride * y, row);
        nv->staging_stale = false;
    } else if (damage) {
        x12_copy_damage(nv->mapped, row, pixels, stride, damage);
    }
    return nv->staging;
}

/* Keep disjoint changes separate across missed frames. Bound both the
 * history of a rarely acquired image and the size of one Vulkan command. */
enum { MAX_UPLOAD_RECTS = 32 };

static void damage_images(struct x12_nvidia *nv, const pixman_region32_t *damage)
{
    if (!damage || !pixman_region32_not_empty(damage)) return;
    for (uint32_t i = 0; i < nv->count; ++i) {
        if (!nv->state[i].initialized) continue;
        pixman_region32_t *area = &nv->state[i].dirty;
        if (!pixman_region32_union(area, area, damage)) {
            pixman_region32_reset(area, &(pixman_box32_t){0, 0, nv->extent.width, nv->extent.height});
        } else if (pixman_region32_n_rects(area) > MAX_UPLOAD_RECTS) {
            pixman_box32_t bounds = *pixman_region32_extents(area);
            pixman_region32_reset(area, &bounds);
        }
    }
}

static void copy_image(struct x12_nvidia *nv, uint32_t index, VkBuffer source)
{
    struct display_image *state = &nv->state[index];
    pixman_box32_t full = {0, 0, nv->extent.width, nv->extent.height};
    int count = 1;
    const pixman_box32_t *boxes = state->initialized ?
        pixman_region32_rectangles(&state->dirty, &count) : &full;
    if (!count) return;
    VkBufferImageCopy copies[MAX_UPLOAD_RECTS];
    for (int i = 0; i < count; ++i) {
        pixman_box32_t box = boxes[i];
        copies[i] = (VkBufferImageCopy){
            .bufferOffset = ((VkDeviceSize)box.y1 * nv->extent.width + box.x1) * 4,
            .bufferRowLength = nv->extent.width,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset = {box.x1, box.y1, 0},
            .imageExtent = {box.x2 - box.x1, box.y2 - box.y1, 1},
        };
    }
    vkCmdCopyBufferToImage(nv->cmd, source, nv->images[index],
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, copies);
}

enum x12_present_result x12_nvidia_present(struct x12_nvidia *nv, const void *pixels, size_t stride,
                        const pixman_region32_t *damage, const struct x12_upload *upload)
{
    if (!finish_upload(nv)) return X12_PRESENT_FAILED;
    damage_images(nv, damage);
    VkBuffer source = upload_source(nv, pixels, stride, damage, upload);
    uint32_t index;
    VkResult r = vkAcquireNextImageKHR(nv->device, nv->chain, 50000000,
                                        nv->acquired, VK_NULL_HANDLE, &index);
    if (r == VK_TIMEOUT || r == VK_NOT_READY)
        return X12_PRESENT_BUSY;
    if (r != VK_SUBOPTIMAL_KHR && !check(r, "vkAcquireNextImageKHR"))
        return X12_PRESENT_FAILED;
    VkCommandBuffer cmd = nv->cmd;
    VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    TRY(vkBeginCommandBuffer(cmd, &begin));
    VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .oldLayout = nv->state[index].initialized ?
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = nv->images[index],
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &barrier);
    copy_image(nv, index, source);
    barrier.oldLayout = barrier.newLayout;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, NULL, 0, NULL, 1, &barrier);
    TRY(vkEndCommandBuffer(cmd));
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &nv->acquired,
        .pWaitDstStageMask = &stage,
        .commandBufferCount = 1, .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &nv->state[index].uploaded,
    };
    TRY(vkQueueSubmit(nv->queue, 1, &submit, nv->ready));
    nv->in_flight = true;
    nv->state[index].initialized = true;
    pixman_region32_clear(&nv->state[index].dirty);
    VkPresentInfoKHR present = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &nv->state[index].uploaded,
        .swapchainCount = 1, .pSwapchains = &nv->chain, .pImageIndices = &index,
    };
    r = vkQueuePresentKHR(nv->present_queue, &present);
    /* The worker returns the page to the compositor immediately after
     * this call. Finish GPU reads before it can be reused or unmapped. */
    if (upload && !finish_upload(nv)) return X12_PRESENT_FAILED;
    return r == VK_SUBOPTIMAL_KHR || check(r, "vkQueuePresentKHR") ?
        X12_PRESENT_QUEUED : X12_PRESENT_FAILED;
}
#else
struct x12_upload *x12_nvidia_import(struct x12_nvidia *nv, void *data, size_t bytes)
{
    (void)nv; (void)data; (void)bytes;
    return NULL;
}
void x12_nvidia_unimport(struct x12_nvidia *nv, struct x12_upload *upload)
{
    (void)nv; (void)upload;
}
struct x12_nvidia *x12_nvidia_open(bool probe, struct x12_modes *modes)
{
    (void)probe; (void)modes;
    fputs("x12: rebuild with Vulkan development headers for --nvidia\n", stderr);
    return NULL;
}
void x12_nvidia_close(struct x12_nvidia *nv) { (void)nv; }
enum x12_present_result x12_nvidia_present(struct x12_nvidia *nv, const void *pixels, size_t stride,
                        const pixman_region32_t *damage, const struct x12_upload *upload)
{
    (void)upload; (void)nv; (void)pixels; (void)stride; (void)damage;
    return X12_PRESENT_FAILED;
}
#endif
