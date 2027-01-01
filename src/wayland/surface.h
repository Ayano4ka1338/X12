#ifndef X12_WAYLAND_SURFACE_H
#define X12_WAYLAND_SURFACE_H

#include <stdbool.h>

struct wlr_surface;

/* For roles whose visibility is controlled by X12. */
void x12_surface_set_mapped(struct wlr_surface *surface, bool mapped);

#endif
