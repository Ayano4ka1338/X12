#include "pixels.h"

#include <drm_fourcc.h>
#include <stdlib.h>
#include <wlr/interfaces/wlr_buffer.h>

static void destroy(struct wlr_buffer *buffer)
{
    struct x12_pixels *pixels = wl_container_of(buffer, pixels, buffer);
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

struct x12_pixels *x12_pixels_create(int width, int height)
{
    if (width <= 0 || height <= 0 ||
        (size_t)width > (SIZE_MAX - sizeof(struct x12_pixels)) /
                        sizeof(uint32_t) / (size_t)height)
        return NULL;
    size_t size = (size_t)width * height * sizeof(uint32_t);
    struct x12_pixels *pixels = calloc(1, sizeof(*pixels) + size);
    if (!pixels)
        return NULL;

    pixels->owners = 1;
    pixels->format = DRM_FORMAT_XRGB8888;
    wlr_buffer_init(&pixels->buffer, &impl, width, height);
    return pixels;
}
