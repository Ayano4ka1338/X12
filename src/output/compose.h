#ifndef X12_COMPOSE_H
#define X12_COMPOSE_H

#include "../core/format.h"
#include <pixman.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* Optional snapshot of the pixels beneath a layer, before blending. */
struct x12_layer_snapshot {
    int x, y, width, height;
    uint32_t *pixels;
};

/* Pixel coordinates, strides and offsets in bytes. Layers are ordered back to front.
 * Without pixels or a mapping callback the layer is a solid fill. ARGB channels are premultiplied. */
struct x12_layer_image {
    const void *pixels;
    size_t stride;
    void *source;
    bool (*map)(struct x12_layer_image *);
    void (*unmap)(struct x12_layer_image *);
    size_t offset;
    /* Inverse mapping from destination pixel centres to buffer coordinates.
     * A zero buffer_width selects the unscaled row-copy path. */
    int buffer_width, buffer_height;
    double sx, sy, xx, xy, yx, yy;
    bool nearest;
    int x, y, width, height;
    uint32_t color;
    struct x12_format format;
    struct x12_layer_snapshot *snapshot;
    pixman_region32_t visible;
};

bool x12_compose(uint32_t *pixels, size_t stride, int width, int height,
                 const pixman_region32_t *damage, struct x12_layer_image *layers,
                 size_t count);

#endif
