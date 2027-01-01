#include "../core/geometry.h"
#include "pointer.h"
#include "surface.h"
#include "../input/seat.h"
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
    struct wlr_seat_client *binding = x12_seat_binding(seat, client);
    if (!binding) return false;
    struct wl_resource *res;
    wl_resource_for_each(res, &binding->pointers)
        if (res == pointer) return wl_resource_get_user_data(res) != NULL;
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

struct constraint_change {
    struct wl_list link;
    uint32_t sequence;
    struct state state;
};

struct x12_constraint {
    struct x12_server *server;
    struct wl_list link;
    struct wl_resource *resource;
    struct wlr_surface *surface;
    struct wl_list changes;
    struct state current;
    struct wl_listener commit, destroy;
    pixman_region32_t region;
    bool locked, persistent;
};

/* Requests in the same commit share a delta. Do not copy regions or
 * allocate state for the common case of commits without any changes. */
static struct state *pending_state(struct x12_constraint *c)
{
    struct constraint_change *change;
    uint32_t seq = c->surface->pending.seq;
    if (!wl_list_empty(&c->changes)) {
        change = wl_container_of(c->changes.prev, change, link);
        if (change->sequence == seq) return &change->state;
    }
    change = calloc(1, sizeof(*change));
    if (!change) {
        wl_resource_post_no_memory(c->resource);
        return NULL;
    }
    change->sequence = seq;
    pixman_region32_init(&change->state.area);
    wl_list_insert(c->changes.prev, &change->link);
    return &change->state;
}

static void drop_change(struct constraint_change *change)
{
    wl_list_remove(&change->link);
    pixman_region32_fini(&change->state.area);
    free(change);
}

static void apply_change(struct state *dst, struct state *src)
{
    if (src->area_changed) {
        pixman_region32_t old = dst->area;
        dst->area = src->area;
        src->area = old;
        dst->limited = src->limited;
    }
    if (src->hint_changed) {
        dst->x = src->x;
        dst->y = src->y;
        dst->hint_changed = true;
    }
}

static struct x12_constraint *lookup(struct x12_server *server, struct wlr_surface *surface)
{
    struct x12_constraint *c;
    wl_list_for_each(c, &server->constraints, link)
        if (c->surface == surface) return c;
    return NULL;
}

static void retire(struct x12_constraint *c)
{
    if (c->server->constraint == c) c->server->constraint = NULL;
    wl_resource_set_user_data(c->resource, NULL);
    wl_list_remove(&c->link);
    wl_list_remove(&c->commit.link);
    wl_list_remove(&c->destroy.link);
    struct constraint_change *change, *tmp;
    wl_list_for_each_safe(change, tmp, &c->changes, link) drop_change(change);
    pixman_region32_fini(&c->current.area);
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
        pointer->focused_surface == c->surface &&
        x >= 0 && y >= 0 && x < c->surface->current.width &&
        y < c->surface->current.height &&
        pixman_region32_contains_point(&c->surface->input_region, x, y, NULL)) {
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
    struct constraint_change *change, *tmp;
    wl_list_for_each_safe(change, tmp, &c->changes, link) {
        if (!x12_surface_update_due(change->sequence, c->surface->current.seq)) break;
        apply_change(&c->current, &change->state);
        drop_change(change);
    }
    const pixman_region32_t *input = &c->surface->input_region;
    if (c->current.limited) pixman_region32_intersect(&c->region, input, &c->current.area);
    else pixman_region32_copy(&c->region, input);
    x12_constraint_update(c->server);
}

static void set_region(struct wl_client *client, struct wl_resource *resource,
                       struct wl_resource *region)
{
    struct x12_constraint *c = wl_resource_get_user_data(resource);
    if (!c) return;
    struct state *pending = pending_state(c);
    if (!pending) return;
    pending->area_changed = true;
    pending->limited = region != NULL;
    if (region && !pixman_region32_copy(&pending->area, wlr_region_from_resource(region)))
        wl_client_post_no_memory(client);
}

static void hint(struct wl_client *client, struct wl_resource *resource, wl_fixed_t x, wl_fixed_t y)
{
    (void)client;
    struct x12_constraint *c = wl_resource_get_user_data(resource);
    if (!c) return;
    struct state *pending = pending_state(c);
    if (!pending) return;
    pending->hint_changed = true;
    pending->x = wl_fixed_to_double(x);
    pending->y = wl_fixed_to_double(y);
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
    struct x12_server *server = wl_resource_get_user_data(manager);
    struct wlr_surface *target = wl_resource_get_user_data(surface);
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
    if (!c) {
        wl_client_post_no_memory(client);
        return;
    }
    c->server = server;
    c->surface = target;
    wl_list_init(&c->changes);
    pixman_region32_init(&c->current.area);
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
    /* The creation region takes effect immediately, unlike set_region. */
    c->current.limited = region != NULL;
    if (region && !pixman_region32_copy(&c->current.area, wlr_region_from_resource(region))) {
        wl_client_post_no_memory(client);
        return;
    }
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
