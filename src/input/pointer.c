#define _POSIX_C_SOURCE 200809L
#include "pointer.h"
#include "seat.h"
#include "../server/server.h"
#include <time.h>
#include <wlr/types/wlr_compositor.h>

void x12_seat_cancel_pointer_grab(struct wlr_seat *seat)
{
    if (!x12_pointer_grabbed(seat)) return;
    struct wlr_seat_pointer_state *pointer = &seat->pointer_state;
    struct wlr_seat_pointer_grab *grab = pointer->grab;
    /* Restore normal routing before callbacks can re-enter input handling.
     * The cancel callback may free the grab. */
    pointer->grab = pointer->default_grab;
    wl_signal_emit_mutable(&seat->events.pointer_grab_end, grab);
    if (grab->interface->cancel) grab->interface->cancel(grab);
}

static void pointer_surface_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct wlr_seat_pointer_state *p = wl_container_of(listener, p, surface_destroy);
    wl_list_remove(&listener->link);
    wl_list_init(&listener->link);
    struct wlr_seat_pointer_focus_change_event event = {
        .seat = p->seat, .old_surface = p->focused_surface,
    };
    p->focused_surface = NULL;
    p->focused_client = NULL;
    p->sx = p->sy = 0;
    wl_signal_emit_mutable(&p->events.focus_change, &event);
}

static void pointer_frame(struct wl_resource *res)
{
    if (wl_resource_get_version(res) >= WL_POINTER_FRAME_SINCE_VERSION)
        wl_pointer_send_frame(res);
}

void x12_seat_pointer_focus(struct wlr_seat *seat, struct wlr_surface *surface, double x, double y)
{
    struct wlr_seat_pointer_state *p = &seat->pointer_state;
    if (x12_pointer_grabbed(seat)) {
        if (surface) p->grab->interface->enter(p->grab, surface, x, y);
        else p->grab->interface->clear_focus(p->grab);
        return;
    }
    if (surface == p->focused_surface) return;
    struct wlr_seat_pointer_focus_change_event event = {
        .seat = seat, .old_surface = p->focused_surface, .new_surface = surface, .sx = x, .sy = y,
    };
    struct wlr_seat_client *next = surface ?
        x12_seat_binding(seat, wl_resource_get_client(surface->resource)) : NULL;
    struct wl_resource *res;
    if (p->focused_client) {
        uint32_t serial = wlr_seat_client_next_serial(p->focused_client);
        wl_resource_for_each(res, &p->focused_client->pointers) {
            if (!wl_resource_get_user_data(res)) continue;
            wl_pointer_send_leave(res, serial, p->focused_surface->resource);
            /* Group a crossing within one client into a single frame. */
            if (p->focused_client != next) pointer_frame(res);
        }
    }
    if (p->focused_surface) wl_list_remove(&p->surface_destroy.link);
    wl_list_init(&p->surface_destroy.link);
    p->focused_surface = surface;
    p->focused_client = next;
    p->sx = x;
    p->sy = y;
    if (surface) {
        p->surface_destroy.notify = pointer_surface_destroyed;
        wl_signal_add(&surface->events.destroy, &p->surface_destroy);
    }
    if (next) {
        uint32_t serial = wlr_seat_client_next_serial(next);
        wl_resource_for_each(res, &next->pointers) {
            if (!wl_resource_get_user_data(res)) continue;
            wl_pointer_send_enter(res, serial, surface->resource,
                                  wl_fixed_from_double(x), wl_fixed_from_double(y));
            pointer_frame(res);
        }
    }
    wl_signal_emit_mutable(&p->events.focus_change, &event);
}

/* Keep explicit protocol grabs in control. For normal seat focus the
 * coordinates, wheel precision and frame boundaries are managed here. */
void x12_seat_motion(struct x12_server *server, uint32_t time, double x, double y)
{
    struct wlr_seat *seat = server->seat;
    struct wlr_seat_pointer_state *p = &seat->pointer_state;
    clock_gettime(CLOCK_MONOTONIC, &seat->last_event);
    if (x12_pointer_grabbed(seat)) {
        p->grab->interface->motion(p->grab, time, x, y);
        return;
    }
    if (!p->focused_client) return;
    wl_fixed_t sx = wl_fixed_from_double(x), sy = wl_fixed_from_double(y);
    bool changed = sx != wl_fixed_from_double(p->sx) || sy != wl_fixed_from_double(p->sy);
    p->sx = x;
    p->sy = y;
    if (!changed) return;
    server->pointer_frame_pending = true;
    struct wl_resource *res;
    wl_resource_for_each(res, &p->focused_client->pointers)
        if (wl_resource_get_user_data(res)) wl_pointer_send_motion(res, time, sx, sy);
}

void x12_seat_button(struct x12_server *server, uint32_t time, uint32_t code, bool pressed)
{
    struct wlr_seat *seat = server->seat;
    struct wlr_seat_pointer_state *p = &seat->pointer_state;
    size_t i = 0;
    while (i < p->button_count && p->buttons[i] != code) ++i;
    if (pressed) {
        if (i != p->button_count || i == WLR_POINTER_BUTTONS_CAP) return;
        p->buttons[p->button_count++] = code;
    } else {
        if (i == p->button_count) return;
        p->buttons[i] = p->buttons[--p->button_count];
        /* Other held buttons retain focus, but cannot reuse this press
         * to start a drag, move or resize after its release. */
        if (code == p->grab_button) {
            p->grab_button = 0;
            p->grab_serial = 0;
            p->grab_time = 0;
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &seat->last_event);
    uint32_t serial = 0;
    bool sent = false;
    if (x12_pointer_grabbed(seat)) {
        serial = p->grab->interface->button(p->grab, time, code, pressed);
        sent = serial != 0;
    } else if (p->focused_client) {
        struct wl_resource *res;
        wl_resource_for_each(res, &p->focused_client->pointers) {
            if (!wl_resource_get_user_data(res)) continue;
            if (!sent) {
                serial = wlr_seat_client_next_serial(p->focused_client);
                sent = true;
            }
            wl_pointer_send_button(res, serial, time, code, pressed);
            server->pointer_frame_pending = true;
        }
    }
    if (pressed && p->button_count == 1) {
        p->grab_serial = serial;
        p->grab_button = sent ? code : 0;
        p->grab_time = time;
    }
}

void x12_seat_axis(struct x12_server *server, uint32_t time, unsigned axis, double delta,
                   int units, unsigned source, unsigned direction)
{
    struct wlr_seat *seat = server->seat;
    struct wlr_seat_pointer_state *p = &seat->pointer_state;
    clock_gettime(CLOCK_MONOTONIC, &seat->last_event);
    if (x12_pointer_grabbed(seat)) {
        p->grab->interface->axis(p->grab, time, axis, delta, units, source, direction);
        return;
    }
    if (!p->focused_client) return;

    /* Multiple pointer resources of different versions can share a seat.
     * Accumulate once per input sample, never once per resource. */
    double legacy = delta;
    int clicks = x12_wheel_steps(&server->legacy_wheel[axis], units, &legacy);
    unsigned sent = server->axis_sources;
    struct wl_resource *res;
    wl_resource_for_each(res, &p->focused_client->pointers) {
        if (!wl_resource_get_user_data(res)) continue;
        int version = wl_resource_get_version(res);
        bool precise = version >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION;
        if (!precise && units && !clicks) continue;
        unsigned bit = precise ? 2 : 1;
        if (version >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION && !(sent & bit)) {
            unsigned type = source;
            if (version < WL_POINTER_AXIS_SOURCE_WHEEL_TILT_SINCE_VERSION &&
                type == WL_POINTER_AXIS_SOURCE_WHEEL_TILT) type = WL_POINTER_AXIS_SOURCE_WHEEL;
            wl_pointer_send_axis_source(res, type);
            server->axis_sources |= bit;
        }
        if (!delta && !units) {
            if (version >= WL_POINTER_AXIS_STOP_SINCE_VERSION)
                wl_pointer_send_axis_stop(res, time, axis);
            continue;
        }
        if (version >= WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION)
            wl_pointer_send_axis_relative_direction(res, axis, direction);
        if (precise && units)
            wl_pointer_send_axis_value120(res, axis, units);
        else if (clicks && version >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION)
            wl_pointer_send_axis_discrete(res, axis, clicks);
        wl_pointer_send_axis(res, time, axis, wl_fixed_from_double(precise ? delta : legacy));
    }
}

void x12_seat_frame(struct x12_server *server)
{
    struct wlr_seat_pointer_state *p = &server->seat->pointer_state;
    unsigned sources = server->axis_sources;
    bool pending = server->pointer_frame_pending;
    server->pointer_frame_pending = false;
    server->axis_sources = 0;
    if (x12_pointer_grabbed(server->seat)) {
        if (p->grab->interface->frame) p->grab->interface->frame(p->grab);
        return;
    }
    if (!p->focused_client || (!pending && !sources)) return;
    struct wl_resource *res;
    wl_resource_for_each(res, &p->focused_client->pointers) {
        if (!wl_resource_get_user_data(res)) continue;
        unsigned bit = wl_resource_get_version(res) >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION ? 2 : 1;
        if (pending || (sources & bit)) pointer_frame(res);
    }
}
