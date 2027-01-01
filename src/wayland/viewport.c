#include "viewport.h"
#include "viewporter-server.h"
#include "../core/geometry.h"
#include <stdlib.h>
#include <wlr/types/wlr_compositor.h>

struct viewport {
    struct wl_resource *resource;
    struct wlr_surface *surface;
    struct wl_listener commit, destroy;
};

/* The protocol addresses the transformed, scaled surface. The sampler
 * needs a rectangle in the original buffer's pixel coordinates. */
void x12_viewport_source(const struct wlr_surface_state *state, struct wlr_fbox *box)
{
    if (!state->viewport.has_src) {
        *box = (struct wlr_fbox){0, 0, state->buffer_width, state->buffer_height};
        return;
    }
    const struct wlr_fbox *src = &state->viewport.src;
    struct x12_axes axes = x12_buffer_axes(state->transform);
    box->x = (axes.swap ? src->y : src->x) * state->scale;
    box->y = (axes.swap ? src->x : src->y) * state->scale;
    box->width = (axes.swap ? src->height : src->width) * state->scale;
    box->height = (axes.swap ? src->width : src->height) * state->scale;
    if (axes.reverse_x) box->x = state->buffer_width - box->x - box->width;
    if (axes.reverse_y) box->y = state->buffer_height - box->y - box->height;
}

static void validate(struct wl_listener *listener, void *data)
{
    (void)data;
    struct viewport *view = wl_container_of(listener, view, commit);
    const struct wlr_surface_state *state = &view->surface->pending;
    if (!state->viewport.has_src) return;
    const struct wlr_fbox *src = &state->viewport.src;
    if (!state->viewport.has_dst &&
        (src->width != (int)src->width || src->height != (int)src->height)) {
        wlr_surface_reject_pending(view->surface, view->resource, WP_VIEWPORT_ERROR_BAD_SIZE,
                                   "fractional source size requires a destination");
        return;
    }
    if (!state->buffer_width || !state->buffer_height) return;
    struct wlr_fbox box;
    x12_viewport_source(state, &box);
    if (box.x < 0 || box.y < 0 || box.x + box.width > state->buffer_width ||
        box.y + box.height > state->buffer_height)
        wlr_surface_reject_pending(view->surface, view->resource, WP_VIEWPORT_ERROR_OUT_OF_BUFFER,
                                   "source rectangle extends outside the buffer");
}

static void detach(struct viewport *view)
{
    wl_list_remove(&view->commit.link);
    wl_list_remove(&view->destroy.link);
    wl_resource_set_user_data(view->resource, NULL);
    free(view);
}

static void surface_gone(struct wl_listener *listener, void *data)
{
    (void)data;
    struct viewport *view = wl_container_of(listener, view, destroy);
    detach(view);
}

static void viewport_gone(struct wl_resource *resource)
{
    struct viewport *view = wl_resource_get_user_data(resource);
    if (!view) return;
    struct wlr_surface_state *state = &view->surface->pending;
    state->viewport.has_src = state->viewport.has_dst = false;
    state->committed |= WLR_SURFACE_STATE_VIEWPORT;
    detach(view);
}

static struct wlr_surface_state *pending(struct wl_resource *resource)
{
    struct viewport *view = wl_resource_get_user_data(resource);
    if (!view) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE, "surface already destroyed");
        return NULL;
    }
    return &view->surface->pending;
}

static void set_source(struct wl_client *client, struct wl_resource *resource, wl_fixed_t x,
                       wl_fixed_t y, wl_fixed_t width, wl_fixed_t height)
{
    (void)client;
    struct wlr_surface_state *state = pending(resource);
    if (!state) return;
    const wl_fixed_t unset = wl_fixed_from_int(-1);
    if (x == unset && y == unset && width == unset && height == unset) {
        state->viewport.has_src = false;
    } else if (x < 0 || y < 0 || width <= 0 || height <= 0) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid source rectangle");
        return;
    } else {
        state->viewport.has_src = true;
        state->viewport.src = (struct wlr_fbox){
            wl_fixed_to_double(x), wl_fixed_to_double(y),
            wl_fixed_to_double(width), wl_fixed_to_double(height),
        };
    }
    state->committed |= WLR_SURFACE_STATE_VIEWPORT;
}

static void set_destination(struct wl_client *client, struct wl_resource *resource,
                            int32_t width, int32_t height)
{
    (void)client;
    struct wlr_surface_state *state = pending(resource);
    if (!state) return;
    if (width == -1 && height == -1) {
        state->viewport.has_dst = false;
    } else if (width <= 0 || height <= 0) {
        wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE, "invalid destination size");
        return;
    } else {
        state->viewport.has_dst = true;
        state->viewport.dst_width = width;
        state->viewport.dst_height = height;
    }
    state->committed |= WLR_SURFACE_STATE_VIEWPORT;
}

static void release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static void get_viewport(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                         struct wl_resource *target)
{
    static const struct wp_viewport_interface impl = {
        .destroy = release, .set_source = set_source, .set_destination = set_destination,
    };
    struct wlr_surface *surface = wl_resource_get_user_data(target);
    if (wl_signal_get(&surface->events.client_commit, validate)) {
        wl_resource_post_error(manager, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                               "surface already has a viewport");
        return;
    }
    struct viewport *view = calloc(1, sizeof(*view));
    if (!view || !(view->resource = wl_resource_create(client, &wp_viewport_interface, 1, id))) {
        free(view);
        wl_client_post_no_memory(client);
        return;
    }
    view->surface = surface;
    view->commit.notify = validate;
    view->destroy.notify = surface_gone;
    wl_signal_add(&surface->events.client_commit, &view->commit);
    wl_signal_add(&surface->events.destroy, &view->destroy);
    wl_resource_set_implementation(view->resource, &impl, view, viewport_gone);
}

static void bind_viewporter(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    static const struct wp_viewporter_interface impl = {
        .destroy = release, .get_viewport = get_viewport,
    };
    struct wl_resource *resource = wl_resource_create(client, &wp_viewporter_interface, version, id);
    if (resource) wl_resource_set_implementation(resource, &impl, NULL, NULL);
    else wl_client_post_no_memory(client);
}

bool x12_viewporter_init(struct wl_display *display)
{
    return wl_global_create(display, &wp_viewporter_interface, 1, NULL, bind_viewporter) != NULL;
}
