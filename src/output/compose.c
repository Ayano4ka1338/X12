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
                for (int x = 0; x < length; x++) dst[x] = layer->color;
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
        if (layer->width <= 0 || layer->height <= 0 ||
            ((layer->pixels || layer->map) && (layer->stride % 4 || layer->stride / 4 < (size_t)layer->width))) {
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
