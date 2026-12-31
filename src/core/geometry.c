#include "geometry.h"
#include <math.h>

/* Surface input regions are clipped to nonnegative surface coordinates.
 * Stop one Wayland fixed-point unit before an exclusive upper edge. */
static bool locate(const pixman_region32_t *region, double x, double y, pixman_box32_t *box)
{
    return x >= 0 && y >= 0 && x < INT32_MAX && y < INT32_MAX &&
           pixman_region32_contains_point(region, (int)x, (int)y, box);
}

/* Follow the swept segment through adjacent Pixman bands. Clamping only
 * its endpoint would allow fast motion to jump across holes. When a wall
 * blocks one axis, retain the remaining motion along the other axis. */
bool x12_confine(const pixman_region32_t *region, double x, double y, double *dx, double *dy)
{
    const double unit = 1.0 / 256;
    double ox = x, oy = y, tx = x + *dx, ty = y + *dy;
    pixman_box32_t b;
    if (!isfinite(tx) || !isfinite(ty) || !locate(region, x, y, &b)) return false;
    int steps = pixman_region32_n_rects(region) + 2;
    while (steps-- > 0) {
        double fx = 2, fy = 2;
        if (tx >= b.x2) fx = (b.x2 - x) / (tx - x);
        else if (tx < b.x1) fx = (b.x1 - x) / (tx - x);
        if (ty >= b.y2) fy = (b.y2 - y) / (ty - y);
        else if (ty < b.y1) fy = (b.y1 - y) / (ty - y);
        if (fx == 2 && fy == 2) {
            x = tx;
            y = ty;
            break;
        }
        double f = fx < fy ? fx : fy;
        bool right = tx > x, down = ty > y;
        double ix = fx > f ? x + f * (tx - x) : right ? b.x2 - unit : b.x1;
        double iy = fy > f ? y + f * (ty - y) : down ? b.y2 - unit : b.y1;
        double nx = fx > f ? ix : right ? b.x2 : b.x1 - unit;
        double ny = fy > f ? iy : down ? b.y2 : b.y1 - unit;
        if (locate(region, nx, ny, &b)) {
            x = nx;
            y = ny;
        } else if (fx == fy && locate(region, nx, iy, &b)) {
            x = nx;
            y = ty = iy;
        } else if (fx == fy && locate(region, ix, ny, &b)) {
            x = tx = ix;
            y = ny;
        } else {
            x = ix;
            y = iy;
            if (fx == f) tx = x;
            if (fy == f) ty = y;
            if (fx == fy || !locate(region, x, y, &b)) break;
        }
    }
    *dx = x - ox;
    *dy = y - oy;
    return true;
}
