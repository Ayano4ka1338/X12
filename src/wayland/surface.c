#include "surface.h"
#include <wlr/types/wlr_subcompositor.h>

static void update_children(struct wl_list *children, bool mapped)
{
    struct wlr_subsurface *child, *next;
    wl_list_for_each_safe(child, next, children, current.link) {
        /* Pending additions become visible on their parent's commit. */
        if (!mapped || child->added)
            x12_surface_set_mapped(child->surface, mapped);
    }
}

void x12_surface_set_mapped(struct wlr_surface *surface, bool mapped)
{
    if (surface->mapped == mapped) return;
    struct wlr_surface_state *state = &surface->current;
    if (mapped && (state->buffer_width <= 0 || state->buffer_height <= 0)) return;

    /* Listeners must see the new parent state during both transitions.
     * Hide the parent first, but finish mapping its children before
     * announcing the complete tree to the compositor. */
    surface->mapped = mapped;
    if (!mapped) {
        wl_signal_emit_mutable(&surface->events.unmap, NULL);
        const struct wlr_surface_role *role = surface->role;
        if (role && role->unmap && (role->no_object || surface->role_resource))
            role->unmap(surface);
    }
    update_children(&state->subsurfaces_below, mapped);
    update_children(&state->subsurfaces_above, mapped);
    if (mapped) wl_signal_emit_mutable(&surface->events.map, NULL);
}
