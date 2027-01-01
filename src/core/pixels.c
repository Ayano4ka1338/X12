#define _DEFAULT_SOURCE
#include "pixels.h"
#include "format.h"

#include <assert.h>
#include <drm_fourcc.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <wlr/interfaces/wlr_buffer.h>

static void destroy(struct wlr_buffer *buffer)
{
    struct x12_pixels *pixels = wl_container_of(buffer, pixels, buffer);
    if (pixels->data != (uint32_t *)(pixels + 1))
        munmap(pixels->data, (size_t)buffer->width * buffer->height * 4);
    free(pixels);
}

static bool begin_access(struct wlr_buffer *buffer, uint32_t flags,
                         void **data, uint32_t *format, size_t *stride)
{
    if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE)
        return false;
    struct x12_pixels *pixels = wl_container_of(buffer, pixels, buffer);
    *data = pixels->data;
    *format = pixels->format;
    *stride = (size_t)buffer->width * sizeof(*pixels->data);
    return true;
}

static void end_access(struct wlr_buffer *buffer)
{
    (void)buffer;
}

static const struct wlr_buffer_impl impl = {
    .destroy = destroy,
    .begin_data_ptr_access = begin_access,
    .end_data_ptr_access = end_access,
};

const struct x12_pixels *x12_pixels_from_buffer(struct wlr_buffer *buffer)
{
    if (!buffer || buffer->impl != &impl) return NULL;
    struct x12_pixels *pixels = wl_container_of(buffer, pixels, buffer);
    return pixels;
}

struct x12_pixels *x12_pixels_retain_buffer(struct wlr_buffer *buffer)
{
    if (!buffer || buffer->impl != &impl || buffer->dropped) return NULL;
    struct x12_pixels *pixels = wl_container_of(buffer, pixels, buffer);
    return x12_pixels_ref(pixels);
}

bool x12_pixels_shm(struct wlr_buffer *buffer, struct wlr_shm_attributes *attrs)
{
    return buffer && buffer->impl->get_shm && buffer->impl->get_shm(buffer, attrs);
}

bool x12_pixels_dmabuf(struct wlr_buffer *buffer, struct wlr_dmabuf_attributes *attrs)
{
    return buffer && buffer->impl->get_dmabuf && buffer->impl->get_dmabuf(buffer, attrs);
}

void x12_pixels_end(struct wlr_buffer *buffer)
{
    buffer->impl->end_data_ptr_access(buffer);
    buffer->accessing_data_ptr = false;
}

static bool map_pixels(struct wlr_buffer *buffer, uint32_t access, struct x12_pixel_map *map)
{
    if (!buffer || buffer->accessing_data_ptr || buffer->width <= 0 || buffer->height <= 0)
        return false;
    /* The producer controls mapping and synchronization. X12 pages use
     * the read-only provider above, client pools may also allow writes. */
    const struct wlr_buffer_impl *provider = buffer->impl;
    struct x12_pixel_map view = {0};
    if (!provider->begin_data_ptr_access || !provider->end_data_ptr_access ||
        !provider->begin_data_ptr_access(buffer, access, &view.data, &view.format, &view.stride))
        return false;
    buffer->accessing_data_ptr = true;
    unsigned bytes = x12_format(view.format).bytes;
    if (!view.data || !bytes || view.stride / bytes < (size_t)buffer->width ||
        view.stride > SIZE_MAX / (size_t)buffer->height ||
        (access == WLR_BUFFER_DATA_PTR_ACCESS_WRITE && view.format != DRM_FORMAT_XRGB8888)) {
        x12_pixels_end(buffer);
        return false;
    }
    *map = view;
    return true;
}

bool x12_pixels_read(struct wlr_buffer *buffer, struct x12_pixel_map *map)
{
    return map_pixels(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, map);
}

bool x12_pixels_write(struct wlr_buffer *buffer, struct x12_pixel_map *map)
{
    return map_pixels(buffer, WLR_BUFFER_DATA_PTR_ACCESS_WRITE, map);
}

/* A foreign producer can destroy its buffer from a release handler. */
static void released_buffer_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    wl_list_remove(&listener->link);
    wl_list_init(&listener->link);
}

static void finish_buffer(struct wlr_buffer *buffer)
{
    if (!buffer->dropped || buffer->n_locks) return;
    /* A handler can acquire and return the same buffer synchronously.
     * Only the outermost release may tear down the signal being emitted. */
    if (wl_signal_get(&buffer->events.destroy, released_buffer_destroyed)) return;
    assert(!buffer->accessing_data_ptr);
    wl_signal_emit_mutable(&buffer->events.destroy, NULL);
    wlr_addon_set_finish(&buffer->addons);
    buffer->impl->destroy(buffer);
}

void x12_buffer_unlock(struct wlr_buffer *buffer)
{
    assert(buffer->n_locks > 0);
    if (--buffer->n_locks) return;

    if (!wl_list_empty(&buffer->events.release.listener_list)) {
        struct wl_listener destroy = {.notify = released_buffer_destroyed};
        wl_signal_add(&buffer->events.destroy, &destroy);
        wl_signal_emit_mutable(&buffer->events.release, NULL);
        if (wl_list_empty(&destroy.link)) return;
        wl_list_remove(&destroy.link);
    }
    finish_buffer(buffer);
}

struct x12_pixels *x12_pixels_ref(struct x12_pixels *pixels)
{
    assert(pixels->owners > 0);
    pixels->owners++;
    return pixels;
}

void x12_pixels_unref(struct x12_pixels *pixels)
{
    assert(pixels->owners > 0);
    if (--pixels->owners) return;
    struct wlr_buffer *buffer = &pixels->buffer;
    buffer->dropped = true;
    finish_buffer(buffer);
}

bool x12_pixels_writable(const struct x12_pixels *pixels)
{
    return pixels->owners == 1 && !pixels->buffer.n_locks &&
           !pixels->buffer.accessing_data_ptr;
}

static struct x12_pixels *allocate(int width, int height, int fd)
{
    if (width <= 0 || height <= 0 ||
        (size_t)width > (SIZE_MAX - sizeof(struct x12_pixels)) /
                        sizeof(uint32_t) / (size_t)height)
        return NULL;
    size_t size = (size_t)width * height * sizeof(uint32_t);
    /* Keep display-sized frames page aligned, with no allocator metadata
     * sharing their first or last page. Small drawables stay inline. */
    bool separate = fd >= 0 || size >= 256 * 1024;
    struct x12_pixels *pixels = calloc(1, sizeof(*pixels) + (separate ? 0 : size));
    if (!pixels)
        return NULL;

    pixels->data = (uint32_t *)(pixels + 1);
    if (separate) {
        int flags = fd >= 0 ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS;
        pixels->data = mmap(NULL, size, PROT_READ | PROT_WRITE, flags, fd, 0);
        if (pixels->data == MAP_FAILED) {
            free(pixels);
            return NULL;
        }
    }
    pixels->private_mapping = separate && fd < 0;
    pixels->owners = 1;
    pixels->format = DRM_FORMAT_XRGB8888;
    struct wlr_buffer *buffer = &pixels->buffer;
    buffer->impl = &impl;
    buffer->width = width;
    buffer->height = height;
    wl_signal_init(&buffer->events.release);
    wl_signal_init(&buffer->events.destroy);
    wlr_addon_set_init(&buffer->addons);
    return pixels;
}

struct x12_pixels *x12_pixels_create(int width, int height)
{
    return allocate(width, height, -1);
}

struct x12_pixels *x12_pixels_map(int width, int height, int fd)
{
    return allocate(width, height, fd);
}
