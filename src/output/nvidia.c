#include "nvidia.h"
#include "damage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if X12_VULKAN
#include <vulkan/vulkan.h>

struct x12_nvidia {
    struct x12_modes *modes;
    VkInstance instance;
    VkPhysicalDevice gpu;
    VkSurfaceKHR surface;
    VkDevice device;
    VkQueue queue;
    VkSwapchainKHR chain;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkBuffer staging;
    VkDeviceMemory memory;
    void *mapped;
    VkFence ready;
    VkSemaphore acquired, *uploaded;
    bool in_flight;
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
        if (nv->uploaded)
            for (uint32_t i = 0; i < nv->count; i++)
                vkDestroySemaphore(d, nv->uploaded[i], NULL);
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
    free(nv->uploaded);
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

static bool find_display(struct x12_nvidia *nv)
{
    const char *extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME};
    VkInstanceCreateInfo info = {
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
    nv->uploaded = calloc(nv->count, sizeof(*nv->uploaded));
    if (!nv->uploaded) return false;
    VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    TRY(vkCreateSemaphore(nv->device, &info, NULL, &nv->acquired));
    for (uint32_t i = 0; i < nv->count; i++)
        TRY(vkCreateSemaphore(nv->device, &info, NULL, &nv->uploaded[i]));
    return true;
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
    VkDeviceQueueCreateInfo queue = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    const char *extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo device = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension,
    };
    TRY(vkCreateDevice(gpu, &device, NULL, &nv->device));
    vkGetDeviceQueue(nv->device, family, 0, &nv->queue);
    if (!prepare_upload(nv, family))
        return false;
    // Creating a display swapchain can take ownership of the monitor.
    if (probe)
        return true;
    VkSwapchainCreateInfoKHR chain = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = nv->surface, .minImageCount = caps.minImageCount,
        .imageFormat = formats[format].format, .imageColorSpace = formats[format].colorSpace,
        .imageExtent = nv->extent, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE,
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
    if (chain.presentMode == VK_PRESENT_MODE_MAILBOX_KHR) {
        if (!caps.maxImageCount || chain.minImageCount < caps.maxImageCount)
            chain.minImageCount++;
        if (vkCreateSwapchainKHR(nv->device, &chain, NULL, &nv->chain) != VK_SUCCESS) {
            chain.presentMode = VK_PRESENT_MODE_FIFO_KHR;
            chain.minImageCount = caps.minImageCount;
        }
    }
    if (chain.presentMode == VK_PRESENT_MODE_FIFO_KHR)
        TRY(vkCreateSwapchainKHR(nv->device, &chain, NULL, &nv->chain));
    return prepare_images(nv);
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

enum x12_present_result x12_nvidia_present(struct x12_nvidia *nv, const void *pixels, size_t stride,
                        const pixman_region32_t *damage)
{
    /* Wait only when the CPU needs to overwrite the previous upload. */
    if (nv->in_flight) {
        TRY(vkWaitForFences(nv->device, 1, &nv->ready, VK_TRUE, UINT64_MAX));
        TRY(vkResetFences(nv->device, 1, &nv->ready));
        nv->in_flight = false;
    }
    /* Keep staging current even when image acquisition times out. */
    if (damage) x12_copy_damage(nv->mapped, (size_t)nv->extent.width * 4, pixels, stride, damage);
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
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = nv->images[index],
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &barrier);
    VkBufferImageCopy copy = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {nv->extent.width, nv->extent.height, 1},
    };
    vkCmdCopyBufferToImage(cmd, nv->staging, barrier.image, barrier.newLayout, 1, &copy);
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
        .signalSemaphoreCount = 1, .pSignalSemaphores = &nv->uploaded[index],
    };
    TRY(vkQueueSubmit(nv->queue, 1, &submit, nv->ready));
    nv->in_flight = true;
    VkPresentInfoKHR present = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &nv->uploaded[index],
        .swapchainCount = 1, .pSwapchains = &nv->chain, .pImageIndices = &index,
    };
    r = vkQueuePresentKHR(nv->queue, &present);
    return r == VK_SUBOPTIMAL_KHR || check(r, "vkQueuePresentKHR") ?
        X12_PRESENT_QUEUED : X12_PRESENT_FAILED;
}
#else
struct x12_nvidia *x12_nvidia_open(bool probe, struct x12_modes *modes)
{
    (void)probe; (void)modes;
    fputs("x12: rebuild with Vulkan development headers for --nvidia\n", stderr);
    return NULL;
}
void x12_nvidia_close(struct x12_nvidia *nv) { (void)nv; }
enum x12_present_result x12_nvidia_present(struct x12_nvidia *nv, const void *pixels, size_t stride,
                        const pixman_region32_t *damage)
{
    (void)nv; (void)pixels; (void)stride; (void)damage;
    return X12_PRESENT_FAILED;
}
#endif
