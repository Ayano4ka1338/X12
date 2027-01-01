#include "../core/geometry.h"
#include "../output/scene.h"
#include "../core/window.h"
#include "../x11/server.h"
#include "decoration.h"
#include "xdg-shell-protocol.h"
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_subcompositor.h>
#include "../input/seat.h"
#include <wlr/util/edges.h>
#include <wlr/util/box.h>

struct x12_toplevel {
    struct x12_window window;
    struct wlr_xdg_toplevel *xdg;
    struct wl_listener map, unmap, commit, destroy;
    struct wl_listener maximize, fullscreen, layout_change, workarea_change, request_move, request_resize, title;
    struct wlr_box grab_geometry;
    double grab_x, grab_y;
    uint32_t resize_edges, resize_serial;
    int requested_width, requested_height;
    struct wl_listener resize_ack;
    bool resize_waiting, resize_pending;
    struct wl_event_source *bridge_fit_timer;
    uint32_t bridge_serial;
    int bridge_width, bridge_height;
    int fitted_width, fitted_height;
    bool covers_output;
    int normal_x, normal_y;
};

struct x12_xdg_scene {
    struct x12_server *server;
    struct wlr_xdg_surface *surface;
    struct wlr_scene_tree *tree, *content;
    struct wl_listener destroy, commit, reposition, layout, popup_destroy, unmap;
};

static int scene_int(int64_t value)
{
    return value < INT32_MIN ? INT32_MIN : value > INT32_MAX ? INT32_MAX : value;
}

struct surface_bounds {
    int64_t left, top, right, bottom;
};

/* Walk only committed subsurfaces. XDG popups have their own geometry and
 * cannot authorize a move or resize of their parent. A focus lookup stops
 * as soon as it finds the target, without computing the bounding box. */
static bool walk_surfaces(struct wlr_surface *surface, int64_t x, int64_t y,
                          struct surface_bounds *bounds, struct wlr_surface *target)
{
    if (surface == target) return true;
    if (bounds) {
        int64_t right = x + surface->current.width, bottom = y + surface->current.height;
        if (x < bounds->left) bounds->left = x;
        if (y < bounds->top) bounds->top = y;
        if (right > bounds->right) bounds->right = right;
        if (bottom > bounds->bottom) bounds->bottom = bottom;
    }

    struct wl_list *layers[] = {&surface->current.subsurfaces_below,
                                &surface->current.subsurfaces_above};
    for (int i = 0; i < 2; i++) {
        struct wlr_subsurface *child;
        wl_list_for_each(child, layers[i], current.link) {
            if (!child->surface->mapped) continue;
            if (walk_surfaces(child->surface, x + child->current.x, y + child->current.y,
                              bounds, target)) return true;
        }
    }
    return false;
}

static struct wlr_box window_geometry(const struct wlr_xdg_surface *xdg)
{
    struct surface_bounds b = {0};
    walk_surfaces(xdg->surface, 0, 0, &b, NULL);

    /* Intersect before narrowing. Nested offsets may extend beyond the
     * coordinate range, and the scene uses the negative of the origin. */
    const struct wlr_box *requested = &xdg->current.geometry;
    if (!x12_box_empty(requested)) {
        int64_t right = (int64_t)requested->x + requested->width;
        int64_t bottom = (int64_t)requested->y + requested->height;
        if (b.left < requested->x) b.left = requested->x;
        if (b.top < requested->y) b.top = requested->y;
        if (b.right > right) b.right = right;
        if (b.bottom > bottom) b.bottom = bottom;
    }
    if (b.left < -INT32_MAX) b.left = -INT32_MAX;
    if (b.top < -INT32_MAX) b.top = -INT32_MAX;
    int64_t width = b.right - b.left, height = b.bottom - b.top;
    if (width <= 0 || height <= 0) return (struct wlr_box){0};
    return (struct wlr_box){b.left, b.top, scene_int(width), scene_int(height)};
}

/* Size and state changes share the serial of the next xdg_surface.configure. */
static uint32_t schedule_size(struct wlr_xdg_toplevel *xdg, int width, int height)
{
    xdg->scheduled.width = width;
    xdg->scheduled.height = height;
    return wlr_xdg_surface_schedule_configure(xdg->base);
}

/* Fold motion into an unsent configure. Once sent, keep just the latest
 * size until the client acknowledges it, independently of monitor speed. */
static void send_resize(struct x12_toplevel *view)
{
    view->resize_pending = false;
    view->resize_waiting = true;
    view->resize_serial = schedule_size(view->xdg,
        view->requested_width, view->requested_height);
}

static void resize_ack(struct wl_listener *listener, void *data)
{
    struct x12_toplevel *view = wl_container_of(listener, view, resize_ack);
    const struct wlr_xdg_surface_configure *config = data;
    if (!view->resize_waiting || config->serial != view->resize_serial) return;
    view->resize_waiting = false;
    if (view->resize_pending && view->window.server->interactive_window == &view->window &&
        !view->xdg->scheduled.fullscreen && !view->xdg->scheduled.maximized)
        send_resize(view);
}

static void xdg_scene_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_xdg_scene *scene = wl_container_of(listener, scene, destroy);
    wl_list_remove(&scene->destroy.link);
    wl_list_remove(&scene->popup_destroy.link);
    wl_list_remove(&scene->unmap.link);
    wl_list_remove(&scene->commit.link);
    wl_list_remove(&scene->reposition.link);
    wl_list_remove(&scene->layout.link);
    free(scene);
}

/* Each axis is independent. XDG specifies flip, then slide, then resize.
 * Final placement also follows X12's screen-edge policy for X11 menus. */
static int64_t anchored(int64_t start, int span, int anchor, int gravity, int size)
{
    int point = anchor < 0 ? 0 : anchor > 0 ? span : span / 2;
    int shift = gravity < 0 ? size : gravity > 0 ? 0 : size / 2;
    return start + point - shift;
}

static int64_t popup_axis(int64_t start, int span, int anchor, int gravity,
                      int min, int extent, int size, unsigned flags)
{
    int64_t end = (int64_t)min + extent;
    int64_t pos = anchored(start, span, anchor, gravity, size);
    if ((pos < min || pos + size > end) && (flags & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X)) {
        int64_t flip = anchored(start, span, -anchor, -gravity, size);
        if (flip >= min && flip + size <= end) pos = flip;
    }
    if (flags & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X) {
        if (pos + size > end) pos = end - size;
        if (pos < min) pos = min;
    }
    return pos;
}

static int clipped_size(int64_t pos, int size, int min, int extent)
{
    int64_t end = (int64_t)min + extent;
    int64_t first = pos > min ? pos : min;
    int64_t last = pos + size < end ? pos + size : end;
    return last > first ? last - first : 0;
}

static struct wlr_box position_popup(const struct wlr_xdg_positioner_rules *rules,
                                     const struct wlr_box *bounds)
{
    /* Anchor and gravity share the same nine directions in xdg-shell. */
    static const struct { int x, y; } dir[] = {
        [XDG_POSITIONER_ANCHOR_NONE] = {0, 0},
        [XDG_POSITIONER_ANCHOR_LEFT] = {-1, 0}, [XDG_POSITIONER_ANCHOR_RIGHT] = {1, 0},
        [XDG_POSITIONER_ANCHOR_TOP] = {0, -1}, [XDG_POSITIONER_ANCHOR_BOTTOM] = {0, 1},
        [XDG_POSITIONER_ANCHOR_TOP_LEFT] = {-1, -1}, [XDG_POSITIONER_ANCHOR_TOP_RIGHT] = {1, -1},
        [XDG_POSITIONER_ANCHOR_BOTTOM_LEFT] = {-1, 1}, [XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT] = {1, 1},
    };
    unsigned a = rules->anchor, g = rules->gravity;
    if (a >= sizeof(dir) / sizeof(*dir)) a = 0;
    if (g >= sizeof(dir) / sizeof(*dir)) g = 0;
    const struct wlr_box *r = &rules->anchor_rect;
    struct wlr_box box = {.width = rules->size.width, .height = rules->size.height};
    int64_t x = popup_axis((int64_t)r->x + rules->offset.x, r->width, dir[a].x, dir[g].x,
                       bounds->x, bounds->width, box.width, rules->constraint_adjustment);
    int64_t y = popup_axis((int64_t)r->y + rules->offset.y, r->height, dir[a].y, dir[g].y,
                       bounds->y, bounds->height, box.height, rules->constraint_adjustment >> 1);
    /* Resize is a single operation. Reject it if either dimension would
     * vanish, then move the original menu back onto the output. */
    int width = box.width, height = box.height;
    if (rules->constraint_adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X)
        width = clipped_size(x, width, bounds->x, bounds->width);
    if (rules->constraint_adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y)
        height = clipped_size(y, height, bounds->y, bounds->height);
    if (width > 0 && height > 0) {
        box.width = width;
        box.height = height;
    }
    box.x = scene_int(x);
    box.y = scene_int(y);
    x12_fit_popup(&box, bounds);
    return box;
}

static void place_popup(struct x12_xdg_scene *scene)
{
    struct wlr_xdg_popup *popup = scene->surface->popup;
    const struct wlr_xdg_positioner_rules *rules = &popup->scheduled.rules;
    const struct wlr_box *anchor = &rules->anchor_rect;
    int px, py;
    x12_scene_origin(&scene->tree->node.parent->node, &px, &py);
    struct wlr_box bounds = x12_popup_bounds(scene->server,
        (double)px + anchor->x + anchor->width / 2.0,
        (double)py + anchor->y + anchor->height / 2.0);
    if (x12_box_empty(&bounds)) return;
    /* Positioner geometry is local to the immediate parent, including
     * for a submenu or a popup attached to a panel. */
    bounds.x -= px;
    bounds.y -= py;
    popup->scheduled.geometry = position_popup(rules, &bounds);
}

static void popup_reposition(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_xdg_scene *scene = wl_container_of(listener, scene, reposition);
    place_popup(scene);
}

static void popup_layout(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_xdg_scene *scene = wl_container_of(listener, scene, layout);
    if (!scene->surface->surface->mapped) return;
    struct wlr_box old = scene->surface->popup->scheduled.geometry;
    place_popup(scene);
    if (!x12_box_equal(&old, &scene->surface->popup->scheduled.geometry))
        wlr_xdg_surface_schedule_configure(scene->surface);
}

static void popup_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_xdg_scene *scene = wl_container_of(listener, scene, popup_destroy);
    struct x12_server *server = scene->server;
    wlr_scene_node_destroy(&scene->tree->node);
    /* A dismissed menu can uncover a stationary pointer. */
    x12_pointer_recheck(server, 0);
}

static void scene_unmap(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_xdg_scene *scene = wl_container_of(listener, scene, unmap);
    wlr_scene_node_set_enabled(&scene->tree->node, false);
}

static void scene_commit(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_xdg_scene *scene = wl_container_of(listener, scene, commit);
    struct wlr_xdg_surface *xdg = scene->surface;
    /* Child popups use the parent window's geometry origin. Shadows and
     * other content outside that geometry offset only the surface tree. */
    struct wlr_box geometry = window_geometry(xdg);
    wlr_scene_node_set_position(&scene->content->node, -geometry.x, -geometry.y);
    if (xdg->role == WLR_XDG_SURFACE_ROLE_POPUP) {
        const struct wlr_box *pos = &xdg->popup->current.geometry;
        wlr_scene_node_set_position(&scene->tree->node, pos->x, pos->y);
    }
    wlr_scene_node_set_enabled(&scene->tree->node, xdg->surface->mapped);
    if (xdg->role == WLR_XDG_SURFACE_ROLE_POPUP && xdg->initial_commit) {
        place_popup(scene);
        wlr_xdg_surface_schedule_configure(scene->surface);
    }
}

/* A live scene owns exactly one commit listener on its wl_surface.
 * Destroying the scene removes the association, even if the surface lives on. */
static struct x12_xdg_scene *scene_for_surface(struct wlr_surface *surface)
{
    struct wl_listener *listener = wl_signal_get(&surface->events.commit, scene_commit);
    struct x12_xdg_scene *scene;
    return listener ? wl_container_of(listener, scene, commit) : NULL;
}

static bool attach_xdg_scene(struct x12_server *server, struct wlr_scene_tree *parent,
                             struct wlr_xdg_surface *surface)
{
    struct x12_xdg_scene *scene = calloc(1, sizeof(*scene));
    if (!scene)
        return false;
    scene->tree = wlr_scene_tree_create(parent);
    if (scene->tree)
        scene->content = wlr_scene_subsurface_tree_create(scene->tree, surface->surface);
    if (!scene->content) {
        if (scene->tree) wlr_scene_node_destroy(&scene->tree->node);
        free(scene);
        return false;
    }

    scene->server = server;
    scene->surface = surface;
    scene->destroy.notify = xdg_scene_destroy;
    wl_signal_add(&scene->tree->node.events.destroy, &scene->destroy);
    wlr_scene_node_set_enabled(&scene->tree->node, false);
    scene->commit.notify = scene_commit;
    wl_signal_add(&surface->surface->events.commit, &scene->commit);
    scene->unmap.notify = scene_unmap;
    wl_signal_add(&surface->surface->events.unmap, &scene->unmap);
    wl_list_init(&scene->popup_destroy.link);
    wl_list_init(&scene->reposition.link);
    wl_list_init(&scene->layout.link);
    if (surface->role == WLR_XDG_SURFACE_ROLE_POPUP) {
        scene->reposition.notify = popup_reposition;
        wl_signal_add(&surface->popup->events.reposition, &scene->reposition);
        scene->layout.notify = popup_layout;
        wl_signal_add(&server->layout.change, &scene->layout);
        scene->popup_destroy.notify = popup_destroy;
        wl_signal_add(&surface->popup->events.destroy, &scene->popup_destroy);
    }
    return true;
}

bool x12_wayland_attach_popup(struct x12_server *server, struct wlr_scene_tree *parent,
                              struct wlr_xdg_popup *popup)
{
    return scene_for_surface(popup->base->surface) ||
        attach_xdg_scene(server, parent, popup->base);
}

static void new_popup(struct wl_listener *listener, void *data)
{
    (void)listener;
    struct wlr_xdg_popup *popup = data;
    /* Layer-shell clients assign the parent after xdg_surface.get_popup. */
    if (!popup->parent || scene_for_surface(popup->base->surface))
        return;
    struct x12_xdg_scene *parent_scene = scene_for_surface(popup->parent);
    if (!parent_scene) {
        wl_resource_post_error(popup->base->client->resource,
            XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT, "Popup has no managed parent");
        return;
    }
    if (!attach_xdg_scene(parent_scene->server, parent_scene->tree, popup->base))
        wl_resource_post_no_memory(popup->resource);
}

static void activate(struct x12_window *window, bool active)
{
    struct x12_toplevel *view = wl_container_of(window, view, window);
    view->xdg->scheduled.activated = active;
    wlr_xdg_surface_schedule_configure(view->xdg->base);
    x12_x11_bridge_focus(window, active);
}

static bool begin_interactive(struct x12_window *window, uint32_t edges)
{
    struct x12_toplevel *view = wl_container_of(window, view, window);
    if (!window->surface->mapped || view->covers_output ||
        view->xdg->requested.fullscreen || view->xdg->requested.maximized)
        return false;

    struct wlr_box geometry = window_geometry(view->xdg->base);
    struct wlr_scene_node *node = &window->tree->node;
    int x = 0, y = 0;
    x12_scene_origin(node, &x, &y);
    view->grab_geometry = (struct wlr_box){x, y, geometry.width, geometry.height};
    view->grab_x = window->server->cursor.x;
    view->grab_y = window->server->cursor.y;
    view->resize_edges = edges;
    view->requested_width = geometry.width;
    view->requested_height = geometry.height;
    if (edges && !window->x11_proxy) {
        view->xdg->scheduled.resizing = true;
        view->resize_serial = wlr_xdg_surface_schedule_configure(view->xdg->base);
    }
    x12_cursor_set_name(window->server,
                        edges ? x12_resize_cursor(edges) : "move");
    return true;
}

static int clamp_size(int64_t size, int minimum, int maximum)
{
    if (minimum < 1)
        minimum = 1;
    if (size < minimum)
        return minimum;
    if (maximum >= minimum && size > maximum)
        return maximum;
    return scene_int(size);
}

static void update_interactive(struct x12_window *window)
{
    struct x12_toplevel *view = wl_container_of(window, view, window);
    int dx = (int)(window->server->cursor.x - view->grab_x);
    int dy = (int)(window->server->cursor.y - view->grab_y);
    struct wlr_box geometry = view->grab_geometry;
    if (!view->resize_edges) {
        if (window->x11_proxy)
            x12_x11_request_bridge_move(window, geometry.x + dx, geometry.y + dy);
        else
            wlr_scene_node_set_position(&window->tree->node, geometry.x + dx, geometry.y + dy);
        return;
    }

    int64_t width = geometry.width, height = geometry.height;
    if (view->resize_edges & WLR_EDGE_LEFT)
        width -= dx;
    else if (view->resize_edges & WLR_EDGE_RIGHT)
        width += dx;
    if (view->resize_edges & WLR_EDGE_TOP)
        height -= dy;
    else if (view->resize_edges & WLR_EDGE_BOTTOM)
        height += dy;

    const struct wlr_xdg_toplevel_state *state = &view->xdg->current;
    width = clamp_size(width, state->min_width, state->max_width);
    height = clamp_size(height, state->min_height, state->max_height);
    if (width == view->requested_width && height == view->requested_height)
        return;
    view->requested_width = width;
    view->requested_height = height;
    if (window->x11_proxy) {
        x12_x11_resize_from_edges(window, &geometry, view->resize_edges, width, height);
    } else if (view->resize_waiting && (!view->xdg->base->configure_idle ||
               view->xdg->base->scheduled_serial != view->resize_serial)) {
        view->resize_pending = true;
    } else {
        send_resize(view);
    }
}

static void end_interactive(struct x12_window *window)
{
    struct x12_toplevel *view = wl_container_of(window, view, window);
    view->resize_waiting = view->resize_pending = false;
    if (view->resize_edges && window->surface->mapped && !window->x11_proxy) {
        view->xdg->scheduled.resizing = false;
        view->resize_serial = schedule_size(view->xdg,
            view->requested_width, view->requested_height);
    } else {
        view->resize_edges = 0;
    }
    x12_cursor_set_name(window->server, "default");
}

static void start_client_interactive(struct x12_toplevel *view,
                                     struct wlr_seat_client *client, uint32_t serial,
                                     uint32_t edges)
{
    struct wlr_seat *seat = view->window.server->seat;
    struct wlr_surface *focus = seat->pointer_state.focused_surface;
    if (client->seat != seat || x12_pointer_grabbed(seat) || !focus ||
        seat->pointer_state.focused_client != client || seat->pointer_state.button_count != 1 ||
        !seat->pointer_state.grab_button || seat->pointer_state.grab_serial != serial ||
        !walk_surfaces(view->window.surface, 0, 0, NULL, focus))
        return;

    x12_window_begin_interactive(&view->window, edges, seat->pointer_state.grab_button);
}

static void request_move(struct wl_listener *listener, void *data)
{
    struct x12_toplevel *view = wl_container_of(listener, view, request_move);
    struct wlr_xdg_toplevel_move_event *event = data;
    start_client_interactive(view, event->seat, event->serial, 0);
}

static void request_resize(struct wl_listener *listener, void *data)
{
    struct x12_toplevel *view = wl_container_of(listener, view, request_resize);
    struct wlr_xdg_toplevel_resize_event *event = data;
    if (event->edges && xdg_toplevel_resize_edge_is_valid(event->edges, 1))
        start_client_interactive(view, event->seat, event->serial, event->edges);
}

static void map(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, map);
    struct wlr_box geometry = window_geometry(view->xdg->base);
    bool bridged = x12_x11_bridge_window(view->window.server->x11, &view->window,
        geometry.width, geometry.height, view->xdg->title, view->xdg->app_id,
        x12_server_decorated(view->xdg));
    wlr_scene_node_set_enabled(&view->window.tree->node, true);
    if (!bridged) {
        x12_window_focus(&view->window);
        x12_pointer_recheck(view->window.server, 0);
    }
}

static void update_bridge_surface(struct x12_toplevel *view, bool fit)
{
    struct x12_xdg_scene *scene = scene_for_surface(view->window.surface);
    if (!scene)
        return;
    if (!fit) {
        wlr_scene_subsurface_tree_set_clip(&scene->content->node, NULL);
        return;
    }
    struct wlr_box geometry = window_geometry(view->xdg->base);
    struct wlr_box clip = {
        .width = scene_int((int64_t)view->bridge_width + (geometry.x > 0 ? geometry.x : 0)),
        .height = scene_int((int64_t)view->bridge_height + (geometry.y > 0 ? geometry.y : 0)),
    };
    wlr_scene_subsurface_tree_set_clip(&scene->content->node, &clip);
}

static int fit_bridge_frame(void *data)
{
    struct x12_toplevel *view = data;
    if (!view->window.x11_proxy)
        return 0;
    if (!view->bridge_serial) {
        update_bridge_surface(view, false);
        return 0;
    }
    if (view->window.server->pointer_grab || view->window.server->interactive_window) {
        wl_event_source_timer_update(view->bridge_fit_timer, 50);
        return 0;
    }

    const struct wlr_xdg_surface *base = view->xdg->base;
    if ((int32_t)(base->current.configure_serial - view->bridge_serial) < 0)
        return 0;

    view->bridge_serial = 0;
    struct wlr_box geometry = window_geometry(view->xdg->base);
    if (geometry.width <= 0 || geometry.height <= 0 ||
        (geometry.width == view->bridge_width && geometry.height == view->bridge_height)) {
        update_bridge_surface(view, false);
        return 0;
    }

    view->fitted_width = geometry.width;
    view->fitted_height = geometry.height;
    x12_x11_resize_bridged_window(&view->window, geometry.width, geometry.height);
    /* Restore natural sizing even if the WM declines the correction. */
    wl_event_source_timer_update(view->bridge_fit_timer, 100);
    return 0;
}

static void unmap(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, unmap);
    x12_window_hide(&view->window);
    x12_x11_unbridge_window(&view->window);
    /* Restore pointer focus to the uncovered surface before the next click. */
    x12_pointer_recheck(view->window.server, 0);
    view->bridge_serial = 0;
    view->fitted_width = view->fitted_height = 0;
    if (view->bridge_fit_timer)
        wl_event_source_timer_update(view->bridge_fit_timer, 0);
}

static struct wlr_box output_box(struct x12_toplevel *view)
{
    struct x12_layout *layout = &view->window.server->layout;
    struct wlr_output *output = view->xdg->requested.fullscreen_output;
    if (!view->xdg->requested.fullscreen || !output || !x12_layout_get(layout, output)) {
        struct wlr_scene_node *node = &view->window.tree->node;
        output = x12_layout_at(layout, node->x, node->y);
    }
    if (!output)
        output = x12_layout_center(layout);
    struct wlr_box box = {0};
    if (output && !view->window.nested_output && !view->xdg->requested.fullscreen &&
        view->xdg->requested.maximized)
        x12_output_get_workarea(view->window.server, output, &box);
    else
        x12_layout_box(layout, output, &box);
    return box;
}

static void configure_toplevel(struct x12_toplevel *view)
{
    struct wlr_xdg_toplevel *xdg = view->xdg;
    if (!xdg->base->initialized || view->window.x11_proxy)
        return;

    struct wlr_box box = output_box(view);
    bool fullscreen = (view->window.nested_output || xdg->requested.fullscreen) && box.width && box.height;
    bool maximized = !fullscreen && xdg->requested.maximized && box.width && box.height;
    xdg->scheduled.fullscreen = fullscreen;
    xdg->scheduled.maximized = maximized;
    schedule_size(xdg, fullscreen || maximized ? box.width : 0,
                  fullscreen || maximized ? box.height : 0);
}

static void maximize(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, maximize);
    configure_toplevel(view);
}

static void fullscreen(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, fullscreen);
    configure_toplevel(view);
}

static void layout_change(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, layout_change);
    if (view->window.nested_output || view->xdg->requested.fullscreen || view->xdg->requested.maximized)
        configure_toplevel(view);
}

static void workarea_change(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, workarea_change);
    if (view->xdg->requested.maximized)
        configure_toplevel(view);
}

static void commit(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, commit);
    struct wlr_xdg_toplevel *xdg = view->xdg;
    if (xdg->base->initial_commit) {
        /* The private parent display is reserved for the nested compositor.
         * Fill the output rather than leaving its desktop in a floating window. */
        const char *private_socket = getenv("X12_PARENT_SOCKET");
        if (private_socket && *private_socket && xdg->app_id &&
            (!strcmp(xdg->app_id, "wlroots") || !strcmp(xdg->app_id, "sway")))
            view->window.nested_output = true;
        struct wlr_box box = output_box(view);
        int version = wl_resource_get_version(xdg->resource);
        if (version >= XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION) {
            xdg->scheduled.fields |= WLR_XDG_TOPLEVEL_CONFIGURE_BOUNDS;
            xdg->scheduled.bounds.width = box.width;
            xdg->scheduled.bounds.height = box.height;
        }
        if (version >= XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) {
            xdg->scheduled.fields |= WLR_XDG_TOPLEVEL_CONFIGURE_WM_CAPABILITIES;
            xdg->scheduled.wm_capabilities = WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE |
                                             WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN;
        }
        configure_toplevel(view);
    }

    if (view->window.x11_proxy) {
        if (view->bridge_serial)
            update_bridge_surface(view, true);
        if (view->bridge_fit_timer && view->bridge_serial &&
            (int32_t)(xdg->base->current.configure_serial - view->bridge_serial) >= 0)
            wl_event_source_timer_update(view->bridge_fit_timer, 50);
        return;
    }
    struct wlr_scene_node *node = &view->window.tree->node;
    bool covers = xdg->current.fullscreen || xdg->current.maximized;
    if (covers) {
        if (view->window.server->interactive_window == &view->window)
            x12_window_end_interactive(view->window.server);
        view->resize_edges = 0;
        if (!view->covers_output) {
            view->normal_x = node->x;
            view->normal_y = node->y;
        }
        struct wlr_box box = output_box(view);
        wlr_scene_node_set_position(node, box.x, box.y);
    } else if (view->covers_output) {
        wlr_scene_node_set_position(node, view->normal_x, view->normal_y);
    } else if (view->resize_edges) {
        /* Position left/top edges using the size the client actually committed. */
        struct wlr_box geometry = window_geometry(xdg->base);
        struct wlr_box initial = view->grab_geometry;
        int x = initial.x, y = initial.y;
        if (view->resize_edges & WLR_EDGE_LEFT)
            x = scene_int((int64_t)x + initial.width - geometry.width);
        if (view->resize_edges & WLR_EDGE_TOP)
            y = scene_int((int64_t)y + initial.height - geometry.height);
        wlr_scene_node_set_position(node, x, y);
        if (view->window.server->interactive_window != &view->window &&
            (int32_t)(xdg->base->current.configure_serial - view->resize_serial) >= 0) {
            view->resize_edges = 0;
        }
    }
    if (covers != view->covers_output && view->window.surface->mapped)
        x12_pointer_recheck(view->window.server, 0);
    view->covers_output = covers;
}

static void destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, destroy);
    x12_window_hide(&view->window);
    x12_x11_unbridge_window(&view->window);
    wl_list_remove(&view->map.link);
    wl_list_remove(&view->unmap.link);
    wl_list_remove(&view->commit.link);
    wl_list_remove(&view->destroy.link);
    wl_list_remove(&view->maximize.link);
    wl_list_remove(&view->fullscreen.link);
    wl_list_remove(&view->layout_change.link);
    wl_list_remove(&view->workarea_change.link);
    wl_list_remove(&view->request_move.link);
    wl_list_remove(&view->request_resize.link);
    wl_list_remove(&view->title.link);
    wlr_scene_node_destroy(&view->window.tree->node);
    if (view->bridge_fit_timer)
        wl_event_source_remove(view->bridge_fit_timer);
    wl_list_remove(&view->resize_ack.link);
    free(view);
}

static void configure_size(struct x12_window *window, int width, int height)
{
    struct x12_toplevel *view = wl_container_of(window, view, window);
    uint32_t serial = schedule_size(view->xdg, width, height);
    if (width == view->fitted_width && height == view->fitted_height) {
        view->bridge_serial = 0;
        view->fitted_width = view->fitted_height = 0;
        update_bridge_surface(view, false);
        return;
    }

    view->fitted_width = view->fitted_height = 0;
    view->bridge_width = width;
    view->bridge_height = height;
    view->bridge_serial = serial;
    if (!view->bridge_fit_timer)
        view->bridge_fit_timer = wl_event_loop_add_timer(
            wl_display_get_event_loop(window->server->display), fit_bridge_frame, view);
    if (view->bridge_fit_timer) {
        update_bridge_surface(view, true);
        wl_event_source_timer_update(view->bridge_fit_timer, 50);
    }
}

static void close_window(struct x12_window *window)
{
    struct x12_toplevel *view = wl_container_of(window, view, window);
    xdg_toplevel_send_close(view->xdg->resource);
}

static void title_changed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, title);
    x12_x11_update_window_title(&view->window, view->xdg->title);
}

static void new_toplevel(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, new_toplevel);
    struct wlr_xdg_toplevel *xdg = data;
    struct wlr_surface *surface = xdg->base->surface;
    struct x12_toplevel *view = calloc(1, sizeof(*view));
    if (!view || !x12_window_init(&view->window, server, surface)) {
        free(view);
        wl_resource_post_no_memory(xdg->resource);
        return;
    }
    if (!attach_xdg_scene(server, view->window.tree, xdg->base)) {
        wlr_scene_node_destroy(&view->window.tree->node);
        free(view);
        wl_resource_post_no_memory(xdg->resource);
        return;
    }
    view->xdg = xdg;
    view->resize_ack.notify = resize_ack;
    wl_signal_add(&xdg->base->events.ack_configure, &view->resize_ack);
    view->window.activate = activate;
    view->window.configure_size = configure_size;
    view->window.close = close_window;
    view->title.notify = title_changed;
    wl_signal_add(&xdg->events.set_title, &view->title);
    view->window.begin_interactive = begin_interactive;
    view->window.update_interactive = update_interactive;
    view->window.end_interactive = end_interactive;
    view->map.notify = map;
    view->unmap.notify = unmap;
    view->commit.notify = commit;
    view->destroy.notify = destroy;
    view->maximize.notify = maximize;
    view->fullscreen.notify = fullscreen;
    view->layout_change.notify = layout_change;
    view->workarea_change.notify = workarea_change;
    view->request_move.notify = request_move;
    view->request_resize.notify = request_resize;
    wl_signal_add(&xdg->events.request_move, &view->request_move);
    wl_signal_add(&xdg->events.request_resize, &view->request_resize);
    wl_signal_add(&xdg->events.request_maximize, &view->maximize);
    wl_signal_add(&xdg->events.request_fullscreen, &view->fullscreen);
    wl_signal_add(&server->layout.change, &view->layout_change);
    wl_signal_add(&server->workarea_changed, &view->workarea_change);
    wl_signal_add(&surface->events.map, &view->map);
    wl_signal_add(&surface->events.unmap, &view->unmap);
    wl_signal_add(&surface->events.commit, &view->commit);
    wl_signal_add(&xdg->events.destroy, &view->destroy);
}

bool x12_wayland_init(struct x12_server *server)
{
    struct wlr_xdg_shell *shell = wlr_xdg_shell_create(server->display, 5);
    if (!shell || !x12_decoration_init(server) || !x12_layer_init(server))
        return false;
    server->new_toplevel.notify = new_toplevel;
    wl_signal_add(&shell->events.new_toplevel, &server->new_toplevel);
    server->new_popup.notify = new_popup;
    wl_signal_add(&shell->events.new_popup, &server->new_popup);
    return true;
}
