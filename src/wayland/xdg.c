#include "../core/window.h"
#include <stdlib.h>
#include <wlr/types/wlr_xdg_shell.h>

struct x12_toplevel {
    struct x12_window window;
    struct wlr_xdg_toplevel *xdg;
    struct wl_listener map, unmap, commit, destroy;
};

static void activate(struct x12_window *window, bool active)
{
    struct x12_toplevel *view = wl_container_of(window, view, window);
    wlr_xdg_toplevel_set_activated(view->xdg, active);
}

static void map(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, map);
    wlr_scene_node_set_enabled(&view->window.tree->node, true);
    x12_window_focus(&view->window);
}

static void unmap(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, unmap);
    x12_window_hide(&view->window);
}

static void commit(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, commit);
    if (view->xdg->base->initial_commit)
        wlr_xdg_toplevel_set_size(view->xdg, 0, 0);
}

static void destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_toplevel *view = wl_container_of(listener, view, destroy);
    x12_window_hide(&view->window);
    wl_list_remove(&view->map.link);
    wl_list_remove(&view->unmap.link);
    wl_list_remove(&view->commit.link);
    wl_list_remove(&view->destroy.link);
    wlr_scene_node_destroy(&view->window.tree->node);
    free(view);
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
    if (!wlr_scene_xdg_surface_create(view->window.tree, xdg->base)) {
        wlr_scene_node_destroy(&view->window.tree->node);
        free(view);
        wl_resource_post_no_memory(xdg->resource);
        return;
    }
    view->xdg = xdg;
    view->window.activate = activate;
    view->map.notify = map;
    view->unmap.notify = unmap;
    view->commit.notify = commit;
    view->destroy.notify = destroy;
    wl_signal_add(&surface->events.map, &view->map);
    wl_signal_add(&surface->events.unmap, &view->unmap);
    wl_signal_add(&surface->events.commit, &view->commit);
    wl_signal_add(&xdg->events.destroy, &view->destroy);
}

bool x12_wayland_init(struct x12_server *server)
{
    struct wlr_xdg_shell *shell = wlr_xdg_shell_create(server->display, 3);
    if (!shell)
        return false;
    server->new_toplevel.notify = new_toplevel;
    wl_signal_add(&shell->events.new_toplevel, &server->new_toplevel);
    return true;
}
