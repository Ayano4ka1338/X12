#include "../core/geometry.h"
#include "pointer.h"
#include "../server/server.h"
#include "pointer-constraints-unstable-v1-protocol.h"
#include "relative-pointer-server.h"
#include <stdlib.h>
#include <wlr/backend/session.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_seat.h>

static void release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

/* A client can bind several seats and keep an inert pointer resource
 * after a capability change. Match the exact live binding on our seat. */
static bool active_pointer(struct wlr_seat *seat, struct wl_client *client,
                           struct wl_resource *pointer)
{
    if (!(seat->capabilities & WL_SEAT_CAPABILITY_POINTER)) return false;
    struct wlr_seat_client *binding;
    wl_list_for_each(binding, &seat->clients, link) {
        if (binding->client != client) continue;
        struct wl_resource *res;
        wl_resource_for_each(res, &binding->pointers)
            if (res == pointer) return wl_resource_get_user_data(res) != NULL;
    }
    return false;
}

struct relative {
    struct wl_resource *resource;
    struct wl_list link;
    struct wl_listener pointer_destroy;
};

static void unlink_relative(struct relative *r)
{
    wl_resource_set_user_data(r->resource, NULL);
    wl_list_remove(&r->link);
    wl_list_remove(&r->pointer_destroy.link);
    free(r);
}

static void pointer_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct relative *r = wl_container_of(listener, r, pointer_destroy);
    unlink_relative(r);
}

static void relative_destroyed(struct wl_resource *resource)
{
    struct relative *r = wl_resource_get_user_data(resource);
    if (r) unlink_relative(r);
}

static void get_relative(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                         struct wl_resource *pointer)
{
    static const struct zwp_relative_pointer_v1_interface impl = {.destroy = release};
    struct x12_server *server = wl_resource_get_user_data(manager);
    struct wl_resource *res = wl_resource_create(client, &zwp_relative_pointer_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &impl, NULL, relative_destroyed);
    if (!active_pointer(server->seat, client, pointer)) return;
    struct relative *r = calloc(1, sizeof(*r));
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    r->resource = res;
    wl_resource_set_user_data(res, r);
    r->pointer_destroy.notify = pointer_destroyed;
    wl_resource_add_destroy_listener(pointer, &r->pointer_destroy);
    wl_list_insert(&server->relatives, &r->link);
}

bool x12_relative_subscribed(struct x12_server *server, struct wl_client *client)
{
    struct relative *r;
    wl_list_for_each(r, &server->relatives, link)
        if (wl_resource_get_client(r->resource) == client) return true;
    return false;
}

void x12_relative_motion(struct x12_server *server, uint64_t usec, double dx, double dy,
                         double raw_x, double raw_y)
{
    struct wlr_seat_client *focus = server->seat->pointer_state.focused_client;
    if (!focus) return;
    struct relative *r;
    wl_list_for_each(r, &server->relatives, link) {
        if (wl_resource_get_client(r->resource) != focus->client) continue;
        zwp_relative_pointer_v1_send_relative_motion(r->resource, usec >> 32, (uint32_t)usec,
            wl_fixed_from_double(dx), wl_fixed_from_double(dy),
            wl_fixed_from_double(raw_x), wl_fixed_from_double(raw_y));
    }
}

struct state {
    pixman_region32_t area;
    bool limited, area_changed, hint_changed;
    double x, y;
};

struct x12_constraint {
    struct x12_server *server;
    struct wl_list link;
    struct wl_resource *resource;
    struct wlr_surface_synced synced;
    struct state pending, current;
    struct wl_listener commit, destroy;
    pixman_region32_t region;
    bool locked, persistent;
};

static void init_state(void *data)
{
    struct state *s = data;
    *s = (struct state){0};
    pixman_region32_init(&s->area);
}

static void finish_state(void *data)
{
    struct state *s = data;
    pixman_region32_fini(&s->area);
}

/* Surface commits can be cached for synchronized subsurfaces. Move only
 * fields explicitly changed by the client, preserving earlier hints. */
static void move_state(void *to, void *from)
{
    struct state *dst = to, *src = from;
    if (src->area_changed) {
        pixman_region32_t old = dst->area;
        dst->area = src->area;
        src->area = old;
        dst->limited = src->limited;
        dst->area_changed = true;
        src->area_changed = false;
    }
    if (src->hint_changed) {
        dst->x = src->x;
        dst->y = src->y;
        dst->hint_changed = true;
        src->hint_changed = false;
    }
}

static struct x12_constraint *lookup(struct x12_server *server, struct wlr_surface *surface)
{
    struct x12_constraint *c;
    wl_list_for_each(c, &server->constraints, link)
        if (c->synced.surface == surface) return c;
    return NULL;
}

static void retire(struct x12_constraint *c)
{
    if (c->server->constraint == c) c->server->constraint = NULL;
    wl_resource_set_user_data(c->resource, NULL);
    wl_list_remove(&c->link);
    wl_list_remove(&c->commit.link);
    wl_list_remove(&c->destroy.link);
    wlr_surface_synced_finish(&c->synced);
    pixman_region32_fini(&c->region);
    free(c);
}

static void surface_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_constraint *c = wl_container_of(listener, c, destroy);
    retire(c);
}

static void constraint_destroyed(struct wl_resource *resource)
{
    struct x12_constraint *c = wl_resource_get_user_data(resource);
    if (!c) return;
    struct x12_server *server = c->server;
    struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
    double x = c->current.x, y = c->current.y;
    if (server->constraint == c && c->locked && c->current.hint_changed &&
        pointer->focused_surface == c->synced.surface &&
        x >= 0 && y >= 0 && x < c->synced.surface->current.width &&
        y < c->synced.surface->current.height &&
        pixman_region32_contains_point(&c->synced.surface->input_region, x, y, NULL)) {
        x12_cursor_move_focused(server, x - pointer->sx, y - pointer->sy);
    }
    retire(c);
}

void x12_constraint_update(struct x12_server *server)
{
    struct wlr_seat_pointer_state *p = &server->seat->pointer_state;
    struct wlr_surface *kbd = server->seat->keyboard_state.focused_surface;
    struct x12_constraint *next = NULL, *old = server->constraint;
    if (p->focused_surface && !server->pointer_grab && !server->interactive_window &&
        (!kbd || wl_resource_get_client(kbd->resource) == wl_resource_get_client(p->focused_surface->resource)) &&
        (!server->session || server->session->active)) {
        next = lookup(server, p->focused_surface);
        if (next && (p->sx < 0 || p->sy < 0 ||
            !pixman_region32_contains_point(&next->region, p->sx, p->sy, NULL))) next = NULL;
    }
    if (next == old) return;
    server->constraint = next;
    if (old) {
        if (old->locked) zwp_locked_pointer_v1_send_unlocked(old->resource);
        else zwp_confined_pointer_v1_send_unconfined(old->resource);
        if (!old->persistent) retire(old);
    }
    if (next) {
        if (next->locked) zwp_locked_pointer_v1_send_locked(next->resource);
        else zwp_confined_pointer_v1_send_confined(next->resource);
    }
}

bool x12_pointer_locked(struct x12_server *server)
{
    return server->constraint && server->constraint->locked;
}

bool x12_constrain_motion(struct x12_server *server, double *dx, double *dy)
{
    struct x12_constraint *c = server->constraint;
    if (!c) return true;
    struct wlr_seat_pointer_state *p = &server->seat->pointer_state;
    return !c->locked && x12_confine(&c->region, p->sx, p->sy, dx, dy);
}

static void committed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_constraint *c = wl_container_of(listener, c, commit);
    const pixman_region32_t *input = &c->synced.surface->input_region;
    if (c->current.limited) pixman_region32_intersect(&c->region, input, &c->current.area);
    else pixman_region32_copy(&c->region, input);
    x12_constraint_update(c->server);
}

static void set_region(struct wl_client *client, struct wl_resource *resource,
                       struct wl_resource *region)
{
    struct x12_constraint *c = wl_resource_get_user_data(resource);
    if (!c) return;
    c->pending.area_changed = true;
    c->pending.limited = region != NULL;
    if (region && !pixman_region32_copy(&c->pending.area, wlr_region_from_resource(region)))
        wl_client_post_no_memory(client);
}

static void hint(struct wl_client *client, struct wl_resource *resource, wl_fixed_t x, wl_fixed_t y)
{
    (void)client;
    struct x12_constraint *c = wl_resource_get_user_data(resource);
    if (!c) return;
    c->pending.hint_changed = true;
    c->pending.x = wl_fixed_to_double(x);
    c->pending.y = wl_fixed_to_double(y);
}

static void constrain(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                      struct wl_resource *surface, struct wl_resource *pointer,
                      struct wl_resource *region, uint32_t lifetime, bool locked)
{
    static const struct zwp_locked_pointer_v1_interface lock_impl = {
        .destroy = release, .set_region = set_region, .set_cursor_position_hint = hint,
    };
    static const struct zwp_confined_pointer_v1_interface confine_impl = {
        .destroy = release, .set_region = set_region,
    };
    static const struct wlr_surface_synced_impl sync = {
        .state_size = sizeof(struct state), .init_state = init_state,
        .finish_state = finish_state, .move_state = move_state,
    };
    struct x12_server *server = wl_resource_get_user_data(manager);
    struct wlr_surface *target = wlr_surface_from_resource(surface);
    if (lookup(server, target)) {
        wl_resource_post_error(manager, ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
                               "surface already has a pointer constraint");
        return;
    }
    struct wl_resource *res = wl_resource_create(client, locked ? &zwp_locked_pointer_v1_interface :
                                                  &zwp_confined_pointer_v1_interface, 1, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, locked ? (const void *)&lock_impl : (const void *)&confine_impl,
                                   NULL, constraint_destroyed);
    if (!active_pointer(server->seat, client, pointer)) return;
    struct x12_constraint *c = calloc(1, sizeof(*c));
    if (!c || !wlr_surface_synced_init(&c->synced, target, &sync, &c->pending, &c->current)) {
        free(c);
        wl_client_post_no_memory(client);
        return;
    }
    c->server = server;
    c->resource = res;
    c->locked = locked;
    c->persistent = lifetime == ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT;
    pixman_region32_init(&c->region);
    wl_resource_set_user_data(res, c);
    wl_list_insert(&server->constraints, &c->link);
    c->destroy.notify = surface_destroyed;
    c->commit.notify = committed;
    wl_signal_add(&target->events.destroy, &c->destroy);
    wl_signal_add(&target->events.commit, &c->commit);
    set_region(client, res, region);
    move_state(&c->current, &c->pending);
    committed(&c->commit, target);
}

static void lock(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                 struct wl_resource *surface, struct wl_resource *pointer,
                 struct wl_resource *region, uint32_t lifetime)
{
    constrain(client, manager, id, surface, pointer, region, lifetime, true);
}

static void confine(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                    struct wl_resource *surface, struct wl_resource *pointer,
                    struct wl_resource *region, uint32_t lifetime)
{
    constrain(client, manager, id, surface, pointer, region, lifetime, false);
}

static void bind_constraints(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct zwp_pointer_constraints_v1_interface impl = {
        .destroy = release, .lock_pointer = lock, .confine_pointer = confine,
    };
    struct wl_resource *res = wl_resource_create(client, &zwp_pointer_constraints_v1_interface, version, id);
    if (res) wl_resource_set_implementation(res, &impl, data, NULL);
    else wl_client_post_no_memory(client);
}

static void bind_relative(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct zwp_relative_pointer_manager_v1_interface impl = {
        .destroy = release, .get_relative_pointer = get_relative,
    };
    struct wl_resource *res = wl_resource_create(client, &zwp_relative_pointer_manager_v1_interface, version, id);
    if (res) wl_resource_set_implementation(res, &impl, data, NULL);
    else wl_client_post_no_memory(client);
}

bool x12_pointer_protocols_init(struct x12_server *server)
{
    wl_list_init(&server->relatives);
    wl_list_init(&server->constraints);
    return wl_global_create(server->display, &zwp_relative_pointer_manager_v1_interface, 1,
                            server, bind_relative) &&
           wl_global_create(server->display, &zwp_pointer_constraints_v1_interface, 1,
                            server, bind_constraints);
}
