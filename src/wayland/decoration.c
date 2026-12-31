#include "decoration.h"
#include "../server/server.h"
#include "legacy-decoration-server.h"
#include "xdg-decoration-server.h"
#include <stdlib.h>
#include <wlr/types/wlr_xdg_shell.h>

struct decoration {
    struct wl_resource *resource;
    struct x12_server *server;
    struct wlr_xdg_toplevel *toplevel;
    struct wl_listener destroy, configure, commit, unmap;
    uint32_t mode;
    bool requested;
};

static void release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static void finish(struct wl_resource *resource)
{
    struct decoration *d = wl_resource_get_user_data(resource);
    if (!d) return;
    wl_list_remove(&d->destroy.link);
    if (d->toplevel) {
        wl_list_remove(&d->configure.link);
        wl_list_remove(&d->commit.link);
        wl_list_remove(&d->unmap.link);
    }
    wl_resource_set_user_data(resource, NULL);
    free(d);
}

static void toplevel_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct decoration *d = wl_container_of(listener, d, destroy);
    wl_resource_post_error(d->resource, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ORPHANED,
                           "destroy decoration before xdg_toplevel");
    finish(d->resource);
}

static void surface_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct decoration *d = wl_container_of(listener, d, destroy);
    finish(d->resource);
}

bool x12_server_decorated(struct wlr_xdg_toplevel *toplevel)
{
    struct decoration *d;
    struct wl_listener *listener = wl_signal_get(&toplevel->events.destroy, toplevel_destroy);
    if (listener) {
        d = wl_container_of(listener, d, destroy);
        return d->mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    }
    listener = wl_signal_get(&toplevel->base->surface->events.destroy, surface_destroy);
    if (!listener) return false;
    d = wl_container_of(listener, d, destroy);
    return d->mode == ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER;
}

/* The X11 proxy takes its frame policy at map. Keep that decision stable
 * until unmap, even when a client repeats its preference while mapped. */
static void configure(struct wl_listener *listener, void *data)
{
    (void)data;
    struct decoration *d = wl_container_of(listener, d, configure);
    if (d->mode && !d->requested) return;
    if (!d->mode)
        d->mode = d->server->server_decorations ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE :
                                                 ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    zxdg_toplevel_decoration_v1_send_configure(d->resource, d->mode);
    d->requested = false;
}

static void unmap(struct wl_listener *listener, void *data)
{
    (void)data;
    struct decoration *d = wl_container_of(listener, d, unmap);
    d->mode = 0;
}

static void validate(struct wl_listener *listener, void *data)
{
    (void)data;
    struct decoration *d = wl_container_of(listener, d, commit);
    struct wlr_surface *surface = d->toplevel->base->surface;
    if (!d->mode && surface->pending.buffer)
        wlr_surface_reject_pending(surface, d->resource,
            ZXDG_TOPLEVEL_DECORATION_V1_ERROR_UNCONFIGURED_BUFFER,
            "buffer before decoration configure");
}

static void request_configure(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct decoration *d = wl_resource_get_user_data(resource);
    if (!d) return;
    d->requested = true;
    if (d->toplevel->base->initialized)
        wlr_xdg_surface_schedule_configure(d->toplevel->base);
}

static void set_mode(struct wl_client *client, struct wl_resource *resource, uint32_t mode)
{
    if (mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE &&
        mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE) {
        wl_resource_post_error(resource, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_INVALID_MODE,
                               "invalid decoration mode %u", mode);
        return;
    }
    request_configure(client, resource);
}

static void get_decoration(struct wl_client *client, struct wl_resource *manager,
                           uint32_t id, struct wl_resource *target)
{
    static const struct zxdg_toplevel_decoration_v1_interface impl = {
        .destroy = release, .set_mode = set_mode, .unset_mode = request_configure,
    };
    struct wlr_xdg_toplevel *top = wlr_xdg_toplevel_from_resource(target);
    struct wl_resource *res = wl_resource_create(client, &zxdg_toplevel_decoration_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!top) {
        wl_resource_post_error(res, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ORPHANED, "inert toplevel");
        return;
    }
    struct wlr_surface *surface = top->base->surface;
    if (wl_signal_get(&top->events.destroy, toplevel_destroy)) {
        wl_resource_post_error(res, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED,
                               "duplicate decoration");
        return;
    }
    if (wlr_surface_has_buffer(surface) || (surface->pending.committed & WLR_SURFACE_STATE_BUFFER)) {
        wl_resource_post_error(res, ZXDG_TOPLEVEL_DECORATION_V1_ERROR_UNCONFIGURED_BUFFER,
                               "toplevel already has a buffer");
        return;
    }
    struct decoration *d = calloc(1, sizeof(*d));
    if (!d) {
        wl_client_post_no_memory(client);
        return;
    }
    d->server = wl_resource_get_user_data(manager);
    d->resource = res;
    d->toplevel = top;
    d->destroy.notify = toplevel_destroy;
    d->configure.notify = configure;
    d->commit.notify = validate;
    d->unmap.notify = unmap;
    wl_signal_add(&top->events.destroy, &d->destroy);
    wl_signal_add(&top->base->events.configure, &d->configure);
    wl_signal_add(&surface->events.client_commit, &d->commit);
    wl_signal_add(&surface->events.unmap, &d->unmap);
    wl_resource_set_implementation(res, &impl, d, finish);
    if (top->base->initialized) wlr_xdg_surface_schedule_configure(top->base);
}

static void bind_xdg(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct zxdg_decoration_manager_v1_interface impl = {
        .destroy = release, .get_toplevel_decoration = get_decoration,
    };
    struct wl_resource *res = wl_resource_create(client, &zxdg_decoration_manager_v1_interface,
                                                  version, id);
    if (res) wl_resource_set_implementation(res, &impl, data, NULL);
    else wl_client_post_no_memory(client);
}

static uint32_t legacy_default(struct x12_server *server)
{
    return server->server_decorations ? ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER :
                                        ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_CLIENT;
}

static void legacy_mode(struct wl_client *client, struct wl_resource *resource, uint32_t mode)
{
    (void)client;
    struct decoration *d = wl_resource_get_user_data(resource);
    if (!d) return;
    if (mode <= ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER) d->mode = mode;
    org_kde_kwin_server_decoration_send_mode(resource, d->mode);
}

static void legacy_create(struct wl_client *client, struct wl_resource *manager,
                          uint32_t id, struct wl_resource *target)
{
    static const struct org_kde_kwin_server_decoration_interface impl = {
        .release = release, .request_mode = legacy_mode,
    };
    struct wlr_surface *surface = wlr_surface_from_resource(target);
    struct decoration *d = calloc(1, sizeof(*d));
    if (d) d->resource = wl_resource_create(client, &org_kde_kwin_server_decoration_interface, 1, id);
    if (!d || !d->resource) {
        free(d);
        wl_client_post_no_memory(client);
        return;
    }
    d->destroy.notify = surface_destroy;
    wl_signal_add(&surface->events.destroy, &d->destroy);
    wl_resource_set_implementation(d->resource, &impl, d, finish);
    legacy_mode(client, d->resource, legacy_default(wl_resource_get_user_data(manager)));
}

static void unbind_legacy(struct wl_resource *resource)
{
    wl_list_remove(wl_resource_get_link(resource));
}

static void bind_legacy(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct org_kde_kwin_server_decoration_manager_interface impl = {
        .create = legacy_create,
    };
    struct x12_server *server = data;
    struct wl_resource *res = wl_resource_create(client,
        &org_kde_kwin_server_decoration_manager_interface, version, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &impl, server, unbind_legacy);
    wl_list_insert(&server->decoration_managers, wl_resource_get_link(res));
    org_kde_kwin_server_decoration_manager_send_default_mode(res, legacy_default(server));
}

void x12_wayland_set_window_manager(struct x12_server *server, bool present)
{
    if (server->server_decorations == present) return;
    server->server_decorations = present;
    struct wl_resource *manager;
    wl_resource_for_each(manager, &server->decoration_managers)
        org_kde_kwin_server_decoration_manager_send_default_mode(manager, legacy_default(server));
}

bool x12_decoration_init(struct x12_server *server)
{
    wl_list_init(&server->decoration_managers);
    return wl_global_create(server->display, &zxdg_decoration_manager_v1_interface, 1,
                            server, bind_xdg) &&
           wl_global_create(server->display, &org_kde_kwin_server_decoration_manager_interface,
                            1, server, bind_legacy);
}
