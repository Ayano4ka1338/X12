#ifndef X12_GEOMETRY_H
#define X12_GEOMETRY_H

#include <stdint.h>
#include <stdbool.h>
#include <pixman.h>
#include <wlr/util/box.h>
#include <wayland-server-protocol.h>

struct x12_axes {
    bool swap, reverse_x, reverse_y;
};

/* Map surface axes back to buffer axes, including mirrored quarter turns. */
static inline struct x12_axes x12_buffer_axes(enum wl_output_transform transform)
{
    unsigned rotation = transform & 3;
    struct x12_axes axes = {
        .swap = rotation & 1,
        .reverse_x = rotation == 2 || rotation == 3,
        .reverse_y = rotation == 1 || rotation == 2,
    };
    if (transform & WL_OUTPUT_TRANSFORM_FLIPPED) {
        if (axes.swap) axes.reverse_y = !axes.reverse_y;
        else axes.reverse_x = !axes.reverse_x;
    }
    return axes;
}

/* Output-local pixels to the untransformed backing buffer. Boxes can
 * extend past an edge, e.g. a partially visible window or cursor. */
static inline struct wlr_box x12_buffer_box(struct x12_axes axes, int width, int height,
                                             struct wlr_box box)
{
    if (axes.swap)
        box = (struct wlr_box){box.y, box.x, box.height, box.width};
    if (axes.reverse_x) box.x = width - box.width - box.x;
    if (axes.reverse_y) box.y = height - box.height - box.y;
    return box;
}

static inline bool x12_box_empty(const struct wlr_box *b)
{
    return !b || b->width <= 0 || b->height <= 0;
}

static inline bool x12_box_equal(const struct wlr_box *a, const struct wlr_box *b)
{
    return a->x == b->x && a->y == b->y && a->width == b->width && a->height == b->height;
}

/* Source and destination may alias. Use wide endpoints for off-screen
 * rectangles, then narrow only the overlap, which fits either input. */
static inline bool x12_box_intersection(struct wlr_box *dst, const struct wlr_box *a,
                                        const struct wlr_box *b)
{
    int x = a->x > b->x ? a->x : b->x;
    int y = a->y > b->y ? a->y : b->y;
    int64_t right = (int64_t)a->x + a->width, bottom = (int64_t)a->y + a->height;
    if (right > (int64_t)b->x + b->width) right = (int64_t)b->x + b->width;
    if (bottom > (int64_t)b->y + b->height) bottom = (int64_t)b->y + b->height;
    if (right <= x || bottom <= y) {
        *dst = (struct wlr_box){0};
        return false;
    }
    *dst = (struct wlr_box){x, y, right - x, bottom - y};
    return true;
}

bool x12_confine(const pixman_region32_t *region, double x, double y, double *dx, double *dy);
#endif
