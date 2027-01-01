#include "pixels.h"
#include "format.h"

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

struct x12_pixels *x12_pixels_ref(struct x12_pixels *pixels)
{
    pixels->owners++;
    return pixels;
}

void x12_pixels_unref(struct x12_pixels *pixels)
{
    if (--pixels->owners == 0)
        wlr_buffer_drop(&pixels->buffer);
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
    struct x12_pixels *pixels = calloc(1, sizeof(*pixels) + (fd < 0 ? size : 0));
    if (!pixels)
        return NULL;

    pixels->data = (uint32_t *)(pixels + 1);
    if (fd >= 0) {
        pixels->data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (pixels->data == MAP_FAILED) {
            free(pixels);
            return NULL;
        }
    }
    pixels->owners = 1;
    pixels->format = DRM_FORMAT_XRGB8888;
    wlr_buffer_init(&pixels->buffer, &impl, width, height);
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
