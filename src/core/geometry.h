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

/* Scale shared edges rather than independent sizes. The last logical
 * edge includes any remaining pixels after truncating the output size. */
static inline int64_t x12_pixel_edge(int64_t edge, double scale, int extent)
{
    if (edge > 0 && edge == (int)(extent / scale)) return extent;
    return (int64_t)(edge * scale + (edge < 0 ? -.5 : .5));
}

static inline bool x12_scale_box(struct wlr_box *box, double scale, int width, int height)
{
    int64_t x = x12_pixel_edge(box->x, scale, width);
    int64_t y = x12_pixel_edge(box->y, scale, height);
    int64_t w = x12_pixel_edge((int64_t)box->x + box->width, scale, width) - x;
    int64_t h = x12_pixel_edge((int64_t)box->y + box->height, scale, height) - y;
    if (x < INT32_MIN || x > INT32_MAX || y < INT32_MIN || y > INT32_MAX ||
        w < 0 || w > INT32_MAX || h < 0 || h > INT32_MAX) return false;
    *box = (struct wlr_box){x, y, w, h};
    return true;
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

/* Both rectangles are clipped to the same buffer. */
static inline void x12_box_extend(struct wlr_box *bounds, const struct wlr_box *part)
{
    if (x12_box_empty(part)) return;
    if (x12_box_empty(bounds)) {
        *bounds = *part;
        return;
    }
    int right = bounds->x + bounds->width, bottom = bounds->y + bounds->height;
    if (part->x < bounds->x) bounds->x = part->x;
    if (part->y < bounds->y) bounds->y = part->y;
    if (part->x + part->width > right) right = part->x + part->width;
    if (part->y + part->height > bottom) bottom = part->y + part->height;
    bounds->width = right - bounds->x;
    bounds->height = bottom - bounds->y;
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
