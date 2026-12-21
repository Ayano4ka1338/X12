#include "../core/window.h"
#include "xdg-shell-protocol.h"
#include <stdlib.h>
#include <wlr/types/wlr_xdg_shell.h>

struct x12_toplevel {
    struct x12_window window;
    struct wlr_xdg_toplevel *xdg;
    struct wl_listener map, unmap, commit, destroy;
};

struct x12_xdg_scene {
    struct wlr_xdg_surface *surface;
    struct wlr_scene_tree *tree;
    struct wl_listener destroy, commit;
};

static void xdg_scene_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_xdg_scene *scene = wl_container_of(listener, scene, destroy);
    scene->surface->data = NULL;
    wl_list_remove(&scene->destroy.link);
    wl_list_remove(&scene->commit.link);
    free(scene);
}

static void popup_commit(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_xdg_scene *scene = wl_container_of(listener, scene, commit);
    if (scene->surface->initial_commit)
        wlr_xdg_surface_schedule_configure(scene->surface);
}

static bool attach_xdg_scene(struct wlr_scene_tree *parent,
                             struct wlr_xdg_surface *surface)
{
    struct x12_xdg_scene *scene = calloc(1, sizeof(*scene));
    if (!scene)
        return false;
    scene->tree = wlr_scene_xdg_surface_create(parent, surface);
    if (!scene->tree) {
        free(scene);
        return false;
    }

    scene->surface = surface;
    surface->data = scene;
    scene->destroy.notify = xdg_scene_destroy;
    wl_signal_add(&scene->tree->node.events.destroy, &scene->destroy);
    wl_list_init(&scene->commit.link);
    if (surface->role == WLR_XDG_SURFACE_ROLE_POPUP) {
        scene->commit.notify = popup_commit;
        wl_signal_add(&surface->surface->events.commit, &scene->commit);
    }
    return true;
}

static void new_popup(struct wl_listener *listener, void *data)
{
    (void)listener;
    struct wlr_xdg_popup *popup = data;
    struct wlr_xdg_surface *parent = NULL;
    if (popup->parent)
        parent = wlr_xdg_surface_try_from_wlr_surface(popup->parent);
    struct x12_xdg_scene *parent_scene = parent ? parent->data : NULL;
    if (!parent_scene) {
        wl_resource_post_error(popup->base->client->resource,
            XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT, "Popup has no managed parent");
        return;
    }
    if (!attach_xdg_scene(parent_scene->tree, popup->base))
        wl_resource_post_no_memory(popup->resource);
}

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
    if (!attach_xdg_scene(view->window.tree, xdg->base)) {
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
    server->new_popup.notify = new_popup;
    wl_signal_add(&shell->events.new_popup, &server->new_popup);
    return true;
}
