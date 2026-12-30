#include "../core/window.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_cursor.h>
#include "wlr-layer-shell-unstable-v1-protocol.h"
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_xdg_shell.h>

struct layer_state {
    uint32_t layer, anchor, desired_width, desired_height, keyboard_interactive;
    int32_t exclusive_zone;
    struct {
        int32_t top, right, bottom, left;
    } margin;
};

struct layer_configure {
    struct wl_list link;
    uint32_t serial;
};

struct x12_layer {
    struct x12_window window;
    struct wlr_scene_tree *popup_tree;
    struct wl_resource *resource;
    struct wlr_output *output;
    struct wlr_surface_synced synced;
    struct layer_state pending, current, applied;
    struct wl_list link, configures, popups;
    struct wl_listener output_destroy;
    uint32_t initial_layer;
    bool initialized, configured, reset_on_unmap;
    int width, height, buffer_width, buffer_height;
};

static void send_configure(struct x12_layer *layer, int width, int height)
{
    struct layer_configure *configure = malloc(sizeof(*configure));
    if (!configure) {
        wl_resource_post_no_memory(layer->resource);
        return;
    }
    configure->serial = wl_display_next_serial(layer->window.server->display);
    wl_list_insert(layer->configures.prev, &configure->link);
    zwlr_layer_surface_v1_send_configure(layer->resource, configure->serial, width, height);
}

static int bounded(int64_t value, int minimum, int maximum)
{
    if (value < minimum)
        return minimum;
    if (value > maximum)
        return maximum;
    return (int)value;
}

static int place_axis(int origin, int available, uint32_t requested, int committed_size,
                      bool near, bool far, int32_t near_margin, int32_t far_margin,
                      int *size)
{
    int64_t begin = (int64_t)origin + (near ? near_margin : 0);
    int64_t end = (int64_t)origin + available - (far ? far_margin : 0);
    *size = bounded(requested ? (int64_t)requested : end - begin, 1, INT_MAX);
    int width = committed_size > 0 ? committed_size : *size;
    int64_t offset;
    if (near == far)
        offset = begin + (end - begin - width) / 2;
    else
        offset = near ? begin : end - width;
    return bounded(offset, INT_MIN, INT_MAX);
}

static void reserve_edge(struct wlr_box *area, const struct layer_state *state)
{
    const uint32_t top = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
    const uint32_t bottom = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
    const uint32_t left = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    const uint32_t right = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    int64_t zone = state->exclusive_zone;
    if (state->anchor == top || state->anchor == (top | left | right)) {
        int amount = bounded(zone + state->margin.top, 0, area->height);
        area->y += amount;
        area->height -= amount;
    } else if (state->anchor == bottom || state->anchor == (bottom | left | right)) {
        area->height -= bounded(zone + state->margin.bottom, 0, area->height);
    } else if (state->anchor == left || state->anchor == (left | top | bottom)) {
        int amount = bounded(zone + state->margin.left, 0, area->width);
        area->x += amount;
        area->width -= amount;
    } else if (state->anchor == right || state->anchor == (right | top | bottom)) {
        area->width -= bounded(zone + state->margin.right, 0, area->width);
    }
}

static void arrange_output(struct x12_server *server, struct wlr_output *output)
{
    if (!output || !wlr_output_layout_get(server->layout, output))
        return;
    struct wlr_box full;
    wlr_output_layout_get_box(server->layout, output, &full);
    struct wlr_box usable = full;
    for (int exclusive = 1; exclusive >= 0; --exclusive) {
        for (int level = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
             level >= ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND; --level) {
            struct x12_layer *layer;
            wl_list_for_each(layer, &server->layer_surfaces, link) {
                const struct layer_state *state = &layer->current;
                if (layer->output != output || !layer->initialized ||
                    state->layer != (unsigned)level || (state->exclusive_zone > 0) != exclusive)
                    continue;

                const struct wlr_box *bounds = state->exclusive_zone < 0 ? &full : &usable;
                struct wlr_box geometry;
                geometry.x = place_axis(bounds->x, bounds->width, state->desired_width,
                    layer->buffer_width,
                    state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT,
                    state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
                    state->margin.left, state->margin.right, &geometry.width);
                geometry.y = place_axis(bounds->y, bounds->height, state->desired_height,
                    layer->buffer_height,
                    state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP,
                    state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM,
                    state->margin.top, state->margin.bottom, &geometry.height);
                wlr_scene_node_set_position(&layer->window.tree->node, geometry.x, geometry.y);
                if (layer->popup_tree)
                    wlr_scene_node_set_position(&layer->popup_tree->node, geometry.x, geometry.y);
                if (geometry.width != layer->width || geometry.height != layer->height) {
                    layer->width = geometry.width;
                    layer->height = geometry.height;
                    send_configure(layer, geometry.width, geometry.height);
                }
                if (exclusive && layer->window.surface->mapped)
                    reserve_edge(&usable, state);
            }
        }
    }
    x12_output_set_workarea(output, &usable);
}

static void update_keyboard_focus(struct x12_server *server)
{
    struct x12_window *exclusive = NULL;
    for (int level = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
         level >= ZWLR_LAYER_SHELL_V1_LAYER_TOP && !exclusive; --level) {
        struct wlr_scene_node *node;
        wl_list_for_each_reverse(node, &server->layers[level]->children, link) {
            struct x12_window *window = node->data;
            if (node != &window->tree->node) continue;
            struct x12_layer *layer = wl_container_of(window, layer, window);
            if (node->enabled && layer->current.keyboard_interactive ==
                    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
                exclusive = window;
                break;
            }
        }
    }
    struct x12_window *previous = server->layer_keyboard;
    server->layer_keyboard = exclusive;
    if (exclusive) {
        if (exclusive != server->focused)
            x12_window_set_focus(server, exclusive);
    } else if (server->focused && (server->focused == previous || !server->focused->focusable)) {
        struct x12_window *window = server->focused;
        bool enabled = window->tree->node.enabled;
        x12_window_hide(window);
        wlr_scene_node_set_enabled(&window->tree->node, enabled);
    }
}

static void clear_configures(struct x12_layer *layer)
{
    struct layer_configure *configure, *next;
    wl_list_for_each_safe(configure, next, &layer->configures, link) {
        wl_list_remove(&configure->link);
        free(configure);
    }
}

static void dismiss_popups(struct x12_layer *layer)
{
    while (!wl_list_empty(&layer->popups)) {
        struct wlr_xdg_popup *popup = wl_container_of(layer->popups.next, popup, link);
        wlr_xdg_popup_destroy(popup);
    }
    if (layer->popup_tree) {
        wlr_scene_node_destroy(&layer->popup_tree->node);
        layer->popup_tree = NULL;
    }
}

static void layer_validate_commit(struct wlr_surface *surface)
{
    struct x12_layer *layer = wl_resource_get_user_data(surface->role_resource);
    if (!layer)
        return;
    if (!layer->configured && (surface->pending.committed & WLR_SURFACE_STATE_BUFFER) &&
        surface->pending.buffer) {
        wl_resource_post_error(layer->resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                               "buffer attached before ack_configure");
        return;
    }
    const struct layer_state *state = &layer->pending;
    const uint32_t horizontal = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    const uint32_t vertical = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
    if ((!state->desired_width && (state->anchor & horizontal) != horizontal) ||
        (!state->desired_height && (state->anchor & vertical) != vertical))
        wl_resource_post_error(layer->resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
                               "zero size requires opposite anchors");
}

static void layer_commit(struct wlr_surface *surface)
{
    struct x12_layer *layer = wl_resource_get_user_data(surface->role_resource);
    if (!layer)
        return;
    bool was_mapped = layer->window.tree->node.enabled;
    if (layer->reset_on_unmap || (!wlr_surface_has_buffer(surface) && surface->mapped)) {
        wlr_surface_unmap(surface);
        layer->reset_on_unmap = false;
        return;
    }
    if (wlr_surface_has_buffer(surface) && layer->configured)
        wlr_surface_map(surface);
    int width = surface->mapped ? surface->current.width : 0;
    int height = surface->mapped ? surface->current.height : 0;
    bool arrange = !layer->initialized || surface->mapped != was_mapped ||
        width != layer->buffer_width || height != layer->buffer_height ||
        memcmp(&layer->current, &layer->applied, sizeof(layer->current)) != 0;
    if (!arrange)
        return;
    layer->initialized = true;
    layer->applied = layer->current;
    layer->buffer_width = width;
    layer->buffer_height = height;

    struct x12_server *server = layer->window.server;
    struct wlr_scene_node *node = &layer->window.tree->node;
    struct wlr_scene_tree *parent = server->layers[layer->current.layer];
    if (node->parent != parent)
        wlr_scene_node_reparent(node, parent);
    layer->window.focusable = layer->current.keyboard_interactive !=
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
    wlr_scene_node_set_enabled(node, surface->mapped);
    arrange_output(server, layer->output);
    update_keyboard_focus(server);
}

static void layer_unmap(struct wlr_surface *surface)
{
    struct x12_layer *layer = wl_resource_get_user_data(surface->role_resource);
    if (!layer)
        return;
    struct x12_server *server = layer->window.server;
    layer->reset_on_unmap = true;
    layer->initialized = false;
    layer->configured = false;
    layer->current = layer->pending = (struct layer_state){.layer = layer->initial_layer};
    layer->width = layer->height = 0;
    layer->buffer_width = layer->buffer_height = 0;
    clear_configures(layer);
    dismiss_popups(layer);
    wlr_scene_node_set_enabled(&layer->window.tree->node, false);
    update_keyboard_focus(server);
    x12_window_hide(&layer->window);
    arrange_output(server, layer->output);
}

static void detach_layer(struct x12_layer *layer)
{
    struct x12_server *server = layer->window.server;
    struct wlr_output *output = layer->output;
    wl_resource_set_user_data(layer->resource, NULL);
    wl_list_remove(&layer->link);
    wl_list_remove(&layer->output_destroy.link);
    wlr_surface_synced_finish(&layer->synced);
    clear_configures(layer);
    dismiss_popups(layer);
    wlr_scene_node_set_enabled(&layer->window.tree->node, false);
    update_keyboard_focus(server);
    x12_window_hide(&layer->window);
    wlr_scene_node_destroy(&layer->window.tree->node);
    free(layer);
    arrange_output(server, output);
}

static void layer_destroy(struct wlr_surface *surface)
{
    struct x12_layer *layer = wl_resource_get_user_data(surface->role_resource);
    if (layer)
        detach_layer(layer);
}

static const struct wlr_surface_role layer_role = {
    .name = "zwlr_layer_surface_v1",
    .client_commit = layer_validate_commit,
    .commit = layer_commit,
    .unmap = layer_unmap,
    .destroy = layer_destroy,
};

static void layer_output_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_layer *layer = wl_container_of(listener, layer, output_destroy);
    layer->output = NULL;
    zwlr_layer_surface_v1_send_closed(layer->resource);
    wlr_surface_unmap(layer->window.surface);
    detach_layer(layer);
}

static void set_size(struct wl_client *client, struct wl_resource *resource,
                     uint32_t width, uint32_t height)
{
    (void)client;
    struct x12_layer *layer = wl_resource_get_user_data(resource);
    if (layer) {
        layer->pending.desired_width = width;
        layer->pending.desired_height = height;
    }
}

static void set_anchor(struct wl_client *client, struct wl_resource *resource, uint32_t anchor)
{
    (void)client;
    struct x12_layer *layer = wl_resource_get_user_data(resource);
    if (!layer)
        return;
    if (anchor & ~(ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                   ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR,
                               "invalid anchor bits");
        return;
    }
    layer->pending.anchor = anchor;
}

static void set_exclusive_zone(struct wl_client *client, struct wl_resource *resource, int32_t zone)
{
    (void)client;
    struct x12_layer *layer = wl_resource_get_user_data(resource);
    if (layer)
        layer->pending.exclusive_zone = zone < -1 ? -1 : zone;
}

static void set_margin(struct wl_client *client, struct wl_resource *resource,
                       int32_t top, int32_t right, int32_t bottom, int32_t left)
{
    (void)client;
    struct x12_layer *layer = wl_resource_get_user_data(resource);
    if (layer) {
        layer->pending.margin.top = top;
        layer->pending.margin.right = right;
        layer->pending.margin.bottom = bottom;
        layer->pending.margin.left = left;
    }
}

static void set_keyboard_interactivity(struct wl_client *client, struct wl_resource *resource,
                                       uint32_t mode)
{
    (void)client;
    struct x12_layer *layer = wl_resource_get_user_data(resource);
    if (!layer)
        return;
    if (mode > ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND ||
        (mode == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND &&
         wl_resource_get_version(resource) < 4)) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_KEYBOARD_INTERACTIVITY,
                               "invalid keyboard interactivity");
        return;
    }
    layer->pending.keyboard_interactive = mode;
}

static void set_layer(struct wl_client *client, struct wl_resource *resource, uint32_t level)
{
    (void)client;
    struct x12_layer *layer = wl_resource_get_user_data(resource);
    if (!layer)
        return;
    if (level > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                               "invalid layer");
        return;
    }
    layer->pending.layer = level;
}

static void ack_configure(struct wl_client *client, struct wl_resource *resource, uint32_t serial)
{
    (void)client;
    struct x12_layer *layer = wl_resource_get_user_data(resource);
    if (!layer)
        return;
    struct layer_configure *configure;
    wl_list_for_each(configure, &layer->configures, link) {
        if (configure->serial != serial)
            continue;
        while (true) {
            struct layer_configure *first = wl_container_of(layer->configures.next, first, link);
            bool matched = first == configure;
            wl_list_remove(&first->link);
            free(first);
            if (matched)
                break;
        }
        layer->configured = true;
        return;
    }
    wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                           "unknown configure serial");
}

static void get_popup(struct wl_client *client, struct wl_resource *resource,
                      struct wl_resource *popup_resource)
{
    (void)client;
    struct x12_layer *layer = wl_resource_get_user_data(resource);
    struct wlr_xdg_popup *popup = wlr_xdg_popup_from_resource(popup_resource);
    if (!layer || !popup)
        return;
    if (popup->parent || popup->base->initialized) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                               "popup must be uncommitted and have no parent");
        return;
    }
    popup->parent = layer->window.surface;
    wl_list_insert(&layer->popups, &popup->link);
    struct x12_server *server = layer->window.server;
    struct wlr_scene_tree *parent = layer->window.tree;
    /* A background menu must receive input above transparent icon layers
     * and normal windows, without raising the desktop itself. */
    if (layer->current.layer < ZWLR_LAYER_SHELL_V1_LAYER_TOP) {
        if (!layer->popup_tree) {
            layer->popup_tree = wlr_scene_tree_create(server->layers[ZWLR_LAYER_SHELL_V1_LAYER_TOP]);
            if (!layer->popup_tree) {
                wl_resource_post_no_memory(popup->resource);
                return;
            }
            layer->popup_tree->node.data = &layer->window;
        }
        wlr_scene_node_set_position(&layer->popup_tree->node, parent->node.x, parent->node.y);
        wlr_scene_node_raise_to_top(&layer->popup_tree->node);
        parent = layer->popup_tree;
    }
    if (!x12_wayland_attach_popup(server, parent, popup))
        wl_resource_post_no_memory(popup->resource);
}

static void destroy_resource(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static const struct zwlr_layer_surface_v1_interface layer_surface_impl = {
    .set_size = set_size,
    .set_anchor = set_anchor,
    .set_exclusive_zone = set_exclusive_zone,
    .set_margin = set_margin,
    .set_keyboard_interactivity = set_keyboard_interactivity,
    .get_popup = get_popup,
    .ack_configure = ack_configure,
    .destroy = destroy_resource,
    .set_layer = set_layer,
};

static const struct wlr_surface_synced_impl layer_state_impl = {
    .state_size = sizeof(struct layer_state),
};

static void get_layer_surface(struct wl_client *client, struct wl_resource *shell, uint32_t id,
                              struct wl_resource *surface_resource, struct wl_resource *output_resource,
                              uint32_t level, const char *namespace)
{
    (void)namespace;
    struct x12_server *server = wl_resource_get_user_data(shell);
    struct wlr_surface *surface = wlr_surface_from_resource(surface_resource);
    if (level > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
        wl_resource_post_error(shell, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER, "invalid layer");
        return;
    }
    if (wlr_surface_has_buffer(surface) ||
        ((surface->pending.committed & WLR_SURFACE_STATE_BUFFER) && surface->pending.buffer)) {
        wl_resource_post_error(shell, ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED,
                               "surface already has a buffer");
        return;
    }
    if (!wlr_surface_set_role(surface, &layer_role, shell, ZWLR_LAYER_SHELL_V1_ERROR_ROLE))
        return;
    struct wl_resource *resource = wl_resource_create(client, &zwlr_layer_surface_v1_interface,
                                                       wl_resource_get_version(shell), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &layer_surface_impl, NULL, NULL);
    wlr_surface_set_role_object(surface, resource);
    struct wlr_output *output = output_resource ? wlr_output_from_resource(output_resource) :
        wlr_output_layout_output_at(server->layout, server->cursor->x, server->cursor->y);
    if (!output && !output_resource)
        output = wlr_output_layout_get_center_output(server->layout);
    if (!output || !wlr_output_layout_get(server->layout, output)) {
        zwlr_layer_surface_v1_send_closed(resource);
        return;
    }

    struct x12_layer *layer = calloc(1, sizeof(*layer));
    struct wlr_scene_tree *tree = wlr_scene_tree_create(server->layers[level]);
    if (!layer || !tree || !wlr_scene_subsurface_tree_create(tree, surface) ||
        !wlr_surface_synced_init(&layer->synced, surface, &layer_state_impl,
                                 &layer->pending, &layer->current)) {
        if (tree)
            wlr_scene_node_destroy(&tree->node);
        free(layer);
        wl_resource_post_no_memory(resource);
        return;
    }
    layer->resource = resource;
    layer->output = output;
    layer->initial_layer = layer->pending.layer = level;
    layer->window = (struct x12_window){.server = server, .surface = surface, .tree = tree};
    tree->node.data = &layer->window;
    wlr_scene_node_set_enabled(&tree->node, false);
    wl_list_init(&layer->configures);
    wl_list_init(&layer->popups);
    wl_list_insert(server->layer_surfaces.prev, &layer->link);
    layer->output_destroy.notify = layer_output_destroy;
    wl_signal_add(&output->events.destroy, &layer->output_destroy);
    wl_resource_set_user_data(resource, layer);
}

static const struct zwlr_layer_shell_v1_interface layer_shell_impl = {
    .get_layer_surface = get_layer_surface,
    .destroy = destroy_resource,
};

static void bind_layer_shell(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    struct wl_resource *resource = wl_resource_create(client, &zwlr_layer_shell_v1_interface,
                                                       version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &layer_shell_impl, data, NULL);
}

static void layout_change(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, layer_layout_change);
    struct wlr_output_layout_output *output;
    wl_list_for_each(output, &server->layout->outputs, link)
        arrange_output(server, output->output);
}

bool x12_layer_init(struct x12_server *server)
{
    wl_list_init(&server->layer_surfaces);
    wl_signal_init(&server->workarea_changed);
    for (int level = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
         level <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; ++level) {
        if (level == ZWLR_LAYER_SHELL_V1_LAYER_TOP) {
            server->windows = wlr_scene_tree_create(&server->scene->tree);
            if (!server->windows)
                return false;
        }
        server->layers[level] = wlr_scene_tree_create(&server->scene->tree);
        if (!server->layers[level])
            return false;
    }
    if (!wl_global_create(server->display, &zwlr_layer_shell_v1_interface, 4,
                          server, bind_layer_shell))
        return false;
    server->layer_layout_change.notify = layout_change;
    wl_signal_add(&server->layout->events.change, &server->layer_layout_change);
    return true;
}
