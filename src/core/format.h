#ifndef X12_FORMAT_H
#define X12_FORMAT_H

#include <drm_fourcc.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

struct x12_format {
    uint32_t code;
    unsigned bytes;
    bool alpha;
};

/* A zero byte count leaves unsupported layouts to the renderer. */
static inline struct x12_format x12_format(uint32_t code)
{
    switch (code) {
    case DRM_FORMAT_RGB565:
    case DRM_FORMAT_BGR565:
        return (struct x12_format){code, 2, false};
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_RGBX8888:
    case DRM_FORMAT_BGRX8888:
    case DRM_FORMAT_XRGB2101010:
    case DRM_FORMAT_XBGR2101010:
        return (struct x12_format){code, 4, false};
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_RGBA8888:
    case DRM_FORMAT_BGRA8888:
    case DRM_FORMAT_ARGB2101010:
    case DRM_FORMAT_ABGR2101010:
        return (struct x12_format){code, 4, true};
    default:
        return (struct x12_format){0};
    }
}

static inline uint32_t x12_swap_rb(uint32_t v)
{
    return (v & 0xff00ff00u) | ((v & 255) << 16) | ((v >> 16) & 255);
}

/* Read one packed pixel as premultiplied ARGB. A pool offset or padded
 * row can be unaligned, so avoid typed loads from client memory. */
static inline uint32_t x12_read_pixel(const void *src, struct x12_format format)
{
    if (format.bytes == 2) {
        uint16_t p;
        memcpy(&p, src, sizeof(p));
        unsigned r = p >> 11, g = (p >> 5) & 63, b = p & 31;
        uint32_t v = 0xff000000u | (r << 19) | ((r >> 2) << 16) |
            (g << 10) | ((g >> 4) << 8) | (b << 3) | (b >> 2);
        return format.code == DRM_FORMAT_BGR565 ? x12_swap_rb(v) : v;
    }
    uint32_t v;
    memcpy(&v, src, sizeof(v));
    switch (format.code) {
    case DRM_FORMAT_ARGB8888:
        return v;
    case DRM_FORMAT_XRGB8888:
        return v | 0xff000000u;
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_XBGR8888:
        v = x12_swap_rb(v);
        break;
    case DRM_FORMAT_RGBA8888:
    case DRM_FORMAT_RGBX8888:
    case DRM_FORMAT_BGRA8888:
    case DRM_FORMAT_BGRX8888:
        v = (v >> 8) | (v << 24);
        if (format.code == DRM_FORMAT_BGRA8888 || format.code == DRM_FORMAT_BGRX8888)
            v = x12_swap_rb(v);
        break;
    case DRM_FORMAT_ARGB2101010:
    case DRM_FORMAT_XRGB2101010:
    case DRM_FORMAT_ABGR2101010:
    case DRM_FORMAT_XBGR2101010:
        v = ((v >> 30) * 0x55000000u) | ((v >> 6) & 0xff0000u) |
            ((v >> 4) & 0xff00u) | ((v >> 2) & 255);
        if (format.code == DRM_FORMAT_ABGR2101010 || format.code == DRM_FORMAT_XBGR2101010)
            v = x12_swap_rb(v);
        break;
    }
    return format.alpha ? v : v | 0xff000000u;
}

#endif
