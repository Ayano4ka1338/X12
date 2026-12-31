#ifndef X12_GEOMETRY_H
#define X12_GEOMETRY_H

#include <stdint.h>
#include <stdbool.h>
#include <pixman.h>
#include <wlr/util/box.h>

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
