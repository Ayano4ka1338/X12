#include "compose.h"
#include <string.h>

/* Multiply two eight-bit channels in parallel by coverage / 255, rounded. */
static inline uint32_t attenuate(uint32_t pair, unsigned coverage)
{
    uint32_t v = (pair & 0x00ff00ffu) * coverage + 0x00800080u;
    return ((v + ((v >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
}

static inline uint32_t over(uint32_t src, uint32_t dst)
{
    unsigned inv = 255 - (src >> 24);
    if (!inv) return src;
    if (inv == 255) return dst;
    return 0xff000000u | (src + attenuate(dst, inv) +
                          (attenuate(dst >> 8, inv) << 8));
}

/* Interpolate premultiplied components in pairs without mixing channels. */
static inline uint32_t mix(uint32_t a, uint32_t b, unsigned weight)
{
    const uint32_t mask = 0x00ff00ffu;
    unsigned inv = 256 - weight;
    uint32_t rb = (a & mask) * inv + (b & mask) * weight + 0x00800080u;
    uint32_t ag = ((a >> 8) & mask) * inv + ((b >> 8) & mask) * weight + 0x00800080u;
    return ((rb >> 8) & mask) | (ag & (mask << 8));
}

static inline uint32_t sample(const struct x12_layer_image *layer, double x, double y)
{
    int right = layer->buffer_width - 1, bottom = layer->buffer_height - 1;
    size_t pitch = layer->stride / 4;
    if (!layer->nearest) {
        x -= .5;
        y -= .5;
    }
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > right) x = right;
    if (y > bottom) y = bottom;
    int ix = x, iy = y;
    const uint32_t *p = layer->pixels + layer->offset + (size_t)iy * pitch + ix;
    if (layer->nearest) return *p;
    unsigned fx = (x - ix) * 256 + .5, fy = (y - iy) * 256 + .5;
    uint32_t top = fx ? mix(p[0], p[1], fx) : p[0];
    if (!fy) return top;
    p += pitch;
    return mix(top, fx ? mix(p[0], p[1], fx) : p[0], fy);
}

static void sample_row(const struct x12_layer_image *layer, uint32_t *dst, int x, int y, int n)
{
    double sx = layer->sx + y * layer->yx;
    double sy = layer->sy + y * layer->yy;
    for (int i = 0; i < n; i++) {
        uint32_t color = sample(layer, sx + (x + i) * layer->xx, sy + (x + i) * layer->xy);
        dst[i] = layer->alpha ? over(color, dst[i]) : color;
    }
}

static void paint(uint32_t *pixels, size_t stride, const struct x12_layer_image *layer,
                  const pixman_region32_t *region)
{
    int n;
    const pixman_box32_t *boxes = pixman_region32_rectangles(region, &n);
    for (int i = 0; i < n; i++) {
        const pixman_box32_t *b = &boxes[i];
        int length = b->x2 - b->x1;
        for (int y = b->y1; y < b->y2; y++) {
            uint32_t *dst = pixels + (size_t)y * (stride / 4) + b->x1;
            if (!layer) {
                memset(dst, 0, (size_t)length * 4);
            } else if (!layer->pixels) {
                if (layer->alpha) {
                    for (int x = 0; x < length; x++) dst[x] = over(layer->color, dst[x]);
                } else {
                    for (int x = 0; x < length; x++) dst[x] = layer->color;
                }
            } else if (layer->buffer_width) {
                sample_row(layer, dst, b->x1 - layer->x, y - layer->y, length);
            } else {
                const uint32_t *src = layer->pixels + layer->offset +
                    (size_t)(y - layer->y) * (layer->stride / 4) + (b->x1 - layer->x);
                if (!layer->alpha) memcpy(dst, src, (size_t)length * 4);
                else for (int x = 0; x < length; x++) dst[x] = over(src[x], dst[x]);
            }
        }
    }
}

bool x12_compose(uint32_t *pixels, size_t stride, int width, int height,
                 const pixman_region32_t *damage, struct x12_layer_image *layers,
                 size_t count)
{
    if (!pixels || width <= 0 || height <= 0 || stride % 4 || stride / 4 < (size_t)width)
        return false;
    pixman_region32_t remaining;
    pixman_region32_init(&remaining);
    bool ok = pixman_region32_intersect_rect(&remaining, damage, 0, 0, width, height);
    /* Resolve occlusion before writing any pixels. An opaque fullscreen
     * client costs a single copy even with many windows beneath it. */
    size_t first = count;
    while (ok && first && pixman_region32_not_empty(&remaining)) {
        struct x12_layer_image *layer = &layers[--first];
        pixman_region32_init(&layer->visible);
        int row_width = layer->buffer_width ? layer->buffer_width : layer->width;
        if (layer->width <= 0 || layer->height <= 0 ||
            ((layer->pixels || layer->map) && (layer->stride % 4 || layer->stride / 4 < (size_t)row_width))) {
            ok = false;
            break;
        }
        ok = pixman_region32_intersect_rect(&layer->visible, &remaining,
            layer->x, layer->y, layer->width, layer->height);
        if (ok && !layer->alpha)
            ok = pixman_region32_subtract(&remaining, &remaining, &layer->visible);
    }
    if (ok) paint(pixels, stride, NULL, &remaining);
    for (size_t i = first; i < count; i++) {
        struct x12_layer_image *layer = &layers[i];
        if (ok && pixman_region32_not_empty(&layer->visible)) {
            if (layer->map) ok = layer->map(layer);
            if (ok) {
                paint(pixels, stride, layer, &layer->visible);
                if (layer->unmap) layer->unmap(layer);
            }
        }
        pixman_region32_fini(&layers[i].visible);
    }
    pixman_region32_fini(&remaining);
    return ok;
}
