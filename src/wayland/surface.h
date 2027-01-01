#ifndef X12_WAYLAND_SURFACE_H
#define X12_WAYLAND_SURFACE_H

#include <stdbool.h>
#include <stdint.h>

struct wlr_surface;

/* Commit numbers wrap. A queued update is due once the surface has
 * reached or passed its sequence, including across UINT32_MAX. */
static inline bool x12_surface_update_due(uint32_t sequence, uint32_t current)
{
    return current - sequence <= INT32_MAX;
}

/* For roles whose visibility is controlled by X12. */
void x12_surface_set_mapped(struct wlr_surface *surface, bool mapped);

#endif
