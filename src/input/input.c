#define _POSIX_C_SOURCE 200809L
#include "../core/window.h"
#include "../core/pixels.h"
#include <drm_fourcc.h>
#include <string.h>
#include "../output/fbdev.h"
#include "../x11/server.h"
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <time.h>
#include <wlr/backend/session.h>
#include <wlr/backend/x11.h>
#include <wlr/backend/wayland.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/util/region.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/util/log.h>
#include <wlr/util/edges.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon-names.h>

struct x12_keyboard {
    struct x12_server *server;
    struct wlr_keyboard *device;
    struct wl_list link;
    struct wl_listener key, modifiers, destroy, physical;
    struct wlr_keyboard local;
    bool vt_keys[KEY_CNT];
    bool wayland_keys[KEY_CNT];
    bool terminal_key;
    struct wl_event_source *repeat_timer;
    struct x12_window *repeat_window;
    uint32_t repeat_key;
};

struct x12_pointer {
    struct x12_server *server;
    struct wl_listener destroy;
};

static void update_seat_capabilities(struct x12_server *server)
{
    uint32_t capabilities = 0;
    if (server->pointer_count || !server->session)
        capabilities |= WL_SEAT_CAPABILITY_POINTER;
    if (!wl_list_empty(&server->keyboards))
        capabilities |= WL_SEAT_CAPABILITY_KEYBOARD;
    wlr_seat_set_capabilities(server->seat, capabilities);
}

static void pointer_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_pointer *pointer = wl_container_of(listener, pointer, destroy);
    wl_list_remove(&pointer->destroy.link);
    pointer->server->absolute_device = NULL;
    pointer->server->pointer_count--;
    update_seat_capabilities(pointer->server);
    free(pointer);
}

static struct x12_window *window_at(struct x12_server *server,
                                    struct wlr_surface **surface,
                                    double *sx, double *sy)
{
    struct wlr_scene_node *node = wlr_scene_node_at(
        &server->scene->tree.node, server->cursor->x, server->cursor->y, sx, sy);
    if (!node)
        return server->nested_wayland ? NULL : x12_x11_root_input(server->x11);
    struct wlr_scene_buffer *scene_buffer = NULL;
    if (node->type == WLR_SCENE_NODE_BUFFER) {
        scene_buffer = wlr_scene_buffer_from_node(node);
        struct wlr_scene_surface *hit =
            wlr_scene_surface_try_from_buffer(scene_buffer);
        if (hit)
            *surface = hit->surface;
    }
    for (struct wlr_scene_tree *parent = node->parent; parent;
         parent = parent->node.parent) {
        if (parent->node.data) {
            struct x12_window *window = parent->node.data;
            if (scene_buffer && *surface && *surface == window->surface &&
                scene_buffer->dst_width > 0 && scene_buffer->dst_height > 0 &&
                window->surface->current.width > 0 && window->surface->current.height > 0) {
                *sx *= (double)window->surface->current.width / scene_buffer->dst_width;
                *sy *= (double)window->surface->current.height / scene_buffer->dst_height;
            }
            return window;
        }
    }
    return NULL;
}

static void deliver_input_event(struct x12_window *window, enum x12_input_kind kind,
                                uint32_t time, uint32_t code, bool pressed, bool repeat)
{
    struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(window->server->seat);
    const struct x12_input_event event = {
        .kind = kind,
        .time = time,
        .code = code,
        .pressed = pressed,
        .repeat = repeat,
        .modifiers = keyboard ? keyboard->modifiers.depressed |
            keyboard->modifiers.latched | keyboard->modifiers.locked : 0,
    };
    window->input(window, &event);
}

static void deliver_input(struct x12_window *window, enum x12_input_kind kind,
                          uint32_t time, uint32_t code, bool pressed)
{
    deliver_input_event(window, kind, time, code, pressed, false);
}

/* Minimal themes may lack the X cursor font's cross and resize glyphs. */
static bool fallback_cursor(struct x12_server *server, const char *name)
{
    int ax = 0, ay = 0;
    if (!strcmp(name, "ew-resize")) ax = 1;
    else if (!strcmp(name, "ns-resize")) ay = 1;
    else if (!strcmp(name, "nwse-resize")) ax = ay = 1;
    else if (!strcmp(name, "nesw-resize")) { ax = 1; ay = -1; }
    else if (strcmp(name, "cross") && strcmp(name, "crosshair")) return false;

    struct x12_pixels *pixels = x12_pixels_create(25, 25);
    if (!pixels)
        return false;
    pixels->format = DRM_FORMAT_ARGB8888;
    for (int y = 0; y < 25; ++y) {
        for (int x = 0; x < 25; ++x) {
            if (ax || ay) {
                /* Project onto the arrow and its perpendicular. */
                int u = abs((x - 12) * ax + (y - 12) * ay);
                int v = abs((y - 12) * ax - (x - 12) * ay);
                int tip = ax && ay ? 14 : 10;
                int base = tip / 2;
                bool fill = (v <= 1 && u <= base) || (u >= base && u + v <= tip);
                bool outline = (v <= 2 && u <= base) || (u >= base - 1 && u + v <= tip + 2);
                pixels->data[y * 25 + x] = fill ? 0xffffffff : outline ? 0xff000000 : 0;
                continue;
            }
            int dx = abs(x - 12), dy = abs(y - 12);
            int distance = dx < dy ? dx : dy;
            pixels->data[y * 25 + x] = distance > 1 ? 0 :
                distance == 0 && dx < 12 && dy < 12 ? 0xffffffff : 0xff000000;
        }
    }
    wlr_cursor_set_buffer(server->cursor, &pixels->buffer, 12, 12, 1);
    wlr_buffer_drop(&pixels->buffer);
    return true;
}

static void forget_cursor_surface(struct x12_server *server)
{
    if (server->cursor_surface) {
        wl_list_remove(&server->cursor_surface_destroy.link);
        server->cursor_surface = NULL;
    }
}

static void cursor_surface_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, cursor_surface_destroy);
    forget_cursor_surface(server);
}

static void set_cursor(struct x12_server *server, const char *name)
{
    forget_cursor_surface(server);
    if (server->cursor_name == name)
        return;
    server->cursor_name = name;
    if (!strcmp(name, "none")) {
        wlr_cursor_unset_image(server->cursor);
        return;
    }
    struct wlr_xcursor_manager *manager = server->cursor_manager;
    if (wlr_xcursor_manager_load(manager, 1) &&
        !wlr_xcursor_manager_get_xcursor(manager, name, 1)) {
        if (!strcmp(name, "sb_h_double_arrow"))
            name = "ew-resize";
        else if (!strcmp(name, "sb_v_double_arrow"))
            name = "ns-resize";
        if (!wlr_xcursor_manager_get_xcursor(manager, name, 1)) {
            if (fallback_cursor(server, name))
                return;
            name = "default";
        }
    }
    wlr_cursor_set_xcursor(server->cursor, manager, name);
}

void x12_update_cursor(struct x12_server *server)
{
    struct x12_window *window = server->pointer_grab ? server->pointer_grab : server->pointer_hover;
    if (window && window->input) {
        const char *name = x12_x11_frame_cursor(window);
        if (!name)
            name = window->grab_cursor_name ? window->grab_cursor_name : window->cursor_name;
        set_cursor(server, name ? name : "default");
    } else if (!server->seat->pointer_state.focused_surface) {
        set_cursor(server, "default");
    }
}

static void update_hover(struct x12_server *server, struct x12_window *window, uint32_t time)
{
    if ((server->pointer_grab && !x12_x11_owner_events(server->pointer_grab)) ||
        wlr_seat_pointer_has_grab(server->seat))
        return;
    if (window && window->x11_proxy)
        window = x12_x11_proxy_view(window);
    struct x12_window *hover = window && window->input ? window : NULL;
    if (hover == server->pointer_hover)
        return;
    struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(server->seat);
    uint32_t mods = keyboard ? keyboard->modifiers.depressed |
        keyboard->modifiers.latched | keyboard->modifiers.locked : 0;
    x12_x11_crossing(server->pointer_hover, hover, time, mods);
    server->pointer_hover = hover;
    server->scroll_remainder[0] = server->scroll_remainder[1] = 0;
}

/* A restack or ungrab can change the target without physical mouse motion. */
void x12_pointer_recheck(struct x12_server *server, uint32_t time)
{
    x12_x11_constrain_pointer(server);
    if (server->interactive_window || server->seat->pointer_state.button_count)
        return;
    struct wlr_surface *surface = NULL;
    double sx, sy;
    struct x12_window *window = window_at(server, &surface, &sx, &sy);
    update_hover(server, window, time);
    if (server->pointer_grab || wlr_seat_pointer_has_grab(server->seat))
        return;
    if (surface) {
        /* Establish focus when the scene changes, before the next physical
         * motion. A nested compositor consumes enter and motion separately. */
        wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
        wlr_seat_pointer_notify_motion(server->seat, time, sx, sy);
    } else {
        wlr_seat_pointer_notify_clear_focus(server->seat);
        x12_update_cursor(server);
    }
    wlr_seat_pointer_notify_frame(server->seat);
}

void x12_pointer_motion(struct x12_server *server, uint32_t time)
{
    x12_x11_constrain_pointer(server);
    x12_screen_saver_set(server, false);
    if (server->interactive_window) {
        server->interactive_window->update_interactive(server->interactive_window);
        return;
    }
    struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
    if (pointer->button_count && !wlr_seat_pointer_has_grab(server->seat)) {
        if (pointer->focused_surface) {
            wlr_seat_pointer_notify_motion(server->seat, time,
                server->cursor->x - server->pointer_grab_x,
                server->cursor->y - server->pointer_grab_y);
        }
        return;
    }
    struct wlr_surface *surface = NULL;
    double sx, sy;
    struct x12_window *window = window_at(server, &surface, &sx, &sy);
    update_hover(server, window, time);
    if (server->pointer_grab)
        window = server->pointer_grab;
    if (window && window->input && !wlr_seat_pointer_has_grab(server->seat)) {
        wlr_seat_pointer_notify_clear_focus(server->seat);
        x12_update_cursor(server);
        deliver_input(window, X12_POINTER_MOTION, time, 0, false);
    } else if (surface) {
        wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
        wlr_seat_pointer_notify_motion(server->seat, time, sx, sy);
    } else {
        wlr_seat_pointer_notify_clear_focus(server->seat);
        set_cursor(server, "default");
    }
}

static void detach_constraint(struct x12_server *server)
{
    wl_list_remove(&server->constraint_destroy.link);
    wl_list_remove(&server->constraint_region.link);
    server->constraint = NULL;
}

static void constraint_destroy(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, constraint_destroy);
    (void)data;
    struct wlr_pointer_constraint_v1 *constraint = server->constraint;
    struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
    detach_constraint(server);
    if (constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED &&
        constraint->current.cursor_hint.enabled && pointer->focused_surface == constraint->surface) {
        double x = constraint->current.cursor_hint.x, y = constraint->current.cursor_hint.y;
        if (wlr_surface_point_accepts_input(constraint->surface, x, y)) {
            double ox = server->cursor->x - pointer->sx, oy = server->cursor->y - pointer->sy;
            wlr_cursor_warp_closest(server->cursor, NULL, ox + x, oy + y);
            wlr_seat_pointer_warp(server->seat, server->cursor->x - ox, server->cursor->y - oy);
        }
    }
}

static void update_constraint(struct x12_server *server)
{
    struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
    struct wlr_pointer_constraint_v1 *next = NULL;
    struct wlr_surface *keyboard = server->seat->keyboard_state.focused_surface;
    if (pointer->focused_surface && !server->pointer_grab && !server->interactive_window &&
        (!keyboard || wl_resource_get_client(keyboard->resource) ==
                      wl_resource_get_client(pointer->focused_surface->resource)) &&
        (!server->session || server->session->active)) {
        next = wlr_pointer_constraints_v1_constraint_for_surface(server->constraints,
            pointer->focused_surface, server->seat);
        if (next && !pixman_region32_contains_point(&next->region, pointer->sx, pointer->sy, NULL))
            next = NULL;
    }
    if (next == server->constraint)
        return;
    if (server->constraint) {
        struct wlr_pointer_constraint_v1 *old = server->constraint;
        detach_constraint(server);
        wlr_pointer_constraint_v1_send_deactivated(old);
    }
    if (next) {
        server->constraint = next;
        wl_signal_add(&next->events.destroy, &server->constraint_destroy);
        wl_signal_add(&next->events.set_region, &server->constraint_region);
        wlr_pointer_constraint_v1_send_activated(next);
    }
}

static void constraint_region(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, constraint_region);
    update_constraint(server);
}

static void pointer_focus(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, pointer_focus);
    update_constraint(server);
}

static void keyboard_focus(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, constraint_keyboard_focus);
    update_constraint(server);
}

static void new_constraint(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, new_constraint);
    update_constraint(server);
}

/* A nested compositor converts both wl_pointer.motion and relative_motion
 * into device events. Send a single stream, including at the output edges. */
static bool nested_relative_pointer(struct x12_server *server)
{
    struct x12_window *window = server->focused;
    if (!window || !window->nested_output || !window->surface ||
        window->surface != server->seat->pointer_state.focused_surface)
        return false;
    struct wl_client *client = wl_resource_get_client(window->surface->resource);
    struct wlr_relative_pointer_v1 *relative;
    wl_list_for_each(relative, &server->relative_pointer->relative_pointers, link) {
        if (relative->seat == server->seat && wl_resource_get_client(relative->resource) == client)
            return true;
    }
    return false;
}

static void move_pointer(struct x12_server *server, struct wlr_input_device *device,
                         uint32_t time, double dx, double dy, double raw_x, double raw_y)
{
    struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
    double rel_x = server->absolute_device == device ? raw_x : dx;
    double rel_y = server->absolute_device == device ? raw_y : dy;
    if (pointer->focused_surface && !server->pointer_grab) {
        bool nested = nested_relative_pointer(server);
        /* The child compositor owns the game's lock. It hides the host
         * cursor by detaching its buffer, without locking our wl_pointer.
         * Cursor hiding also occurs during typing. Keep the local position
         * in sync without dispatching a second motion to the child. */
        bool captured = nested && !server->cursor_name &&
            (!server->cursor_surface || !wlr_surface_has_buffer(server->cursor_surface));
        bool locked = server->constraint &&
            server->constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED;
        if (captured || locked) {
            /* Locked clients may read either pair. Keep both in device counts. */
            raw_x *= server->capture_scale;
            raw_y *= server->capture_scale;
            rel_x = raw_x;
            rel_y = raw_y;
        }
        if (!nested || captured || server->constraint)
            wlr_relative_pointer_manager_v1_send_relative_motion(server->relative_pointer,
                server->seat, (uint64_t)time * 1000, rel_x, rel_y, raw_x, raw_y);
        if (captured && !server->constraint) {
            double ox = server->cursor->x - pointer->sx;
            double oy = server->cursor->y - pointer->sy;
            wlr_cursor_move(server->cursor, device, dx, dy);
            wlr_seat_pointer_warp(server->seat, server->cursor->x - ox, server->cursor->y - oy);
            x12_screen_saver_set(server, false);
            return;
        }
    } else if (server->pointer_grab || server->pointer_hover) {
        if (server->pointer_grab && server->pointer_grab->explicit_pointer_grab &&
            server->cursor_name && !strcmp(server->cursor_name, "none")) {
            /* Warp-based games consume core motion instead of XI_RawMotion.
             * Use the same deltas before confinement on both paths. */
            raw_x *= server->capture_scale;
            raw_y *= server->capture_scale;
            dx = rel_x = raw_x;
            dy = rel_y = raw_y;
        }
        x12_x11_relative_motion(server->x11, time, rel_x, rel_y, raw_x, raw_y);
    }
    if (server->constraint && (server->pointer_grab || server->interactive_window))
        update_constraint(server);
    if (server->constraint) {
        double x, y;
        if (server->constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED ||
            !wlr_region_confine(&server->constraint->region, pointer->sx, pointer->sy,
                                pointer->sx + dx, pointer->sy + dy, &x, &y)) {
            x12_screen_saver_set(server, false);
            return;
        }
        dx = x - pointer->sx;
        dy = y - pointer->sy;
    }
    wlr_cursor_move(server->cursor, device, dx, dy);
    x12_pointer_motion(server, time);
    if (pointer->focused_surface && !server->constraint)
        update_constraint(server);
}

static void motion(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, motion);
    struct wlr_pointer_motion_event *event = data;
    if (server->absolute_device == &event->pointer->base)
        server->absolute_device = NULL;
    move_pointer(server, &event->pointer->base, event->time_msec, event->delta_x,
                 event->delta_y, event->unaccel_dx, event->unaccel_dy);
}

static void absolute(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, absolute);
    struct wlr_pointer_motion_absolute_event *event = data;
    struct wlr_input_device *device = &event->pointer->base;
    double x, y;
    wlr_cursor_absolute_to_layout_coords(server->cursor, device, event->x, event->y, &x, &y);
    /* Nested backends report host positions even when our cursor is locked. */
    double dx = x - server->cursor->x, dy = y - server->cursor->y;
    double raw_x = dx, raw_y = dy;
    if (server->absolute_device == device) {
        raw_x = x - server->absolute_x;
        raw_y = y - server->absolute_y;
    }
    server->absolute_device = device;
    server->absolute_x = x;
    server->absolute_y = y;
    move_pointer(server, device, event->time_msec, dx, dy, raw_x, raw_y);
}

static void button(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, button);
    x12_screen_saver_set(server, false);
    struct wlr_pointer_button_event *event = data;
    bool pressed = event->state == WL_POINTER_BUTTON_STATE_PRESSED;
    struct wlr_seat *seat = server->seat;
    struct wlr_seat_pointer_state *pointer = &seat->pointer_state;
    bool explicit_grab = wlr_seat_pointer_has_grab(seat);
    bool x11_grab_active = server->pointer_grab != NULL;
    bool wayland_pressed = false;
    for (size_t i = 0; i < pointer->button_count; ++i) {
        if (pointer->buttons[i] == event->button)
            wayland_pressed = true;
    }

    if (server->interactive_window || server->interactive_button) {
        bool ends = !pressed && event->button == server->interactive_button;
        if (!pressed && wayland_pressed)
            wlr_seat_pointer_notify_button(seat, event->time_msec, event->button, event->state);
        if (ends) {
            x12_window_end_interactive(server);
            x12_pointer_motion(server, event->time_msec);
        }
        return;
    }

    struct wlr_surface *surface = NULL;
    double sx, sy;
    struct x12_window *window = window_at(server, &surface, &sx, &sy);
    if (!pointer->button_count && !explicit_grab) {
        if (server->pointer_grab)
            window = server->pointer_grab;
        if (window && window->input) {
            if (event->button < BTN_LEFT || event->button > BTN_TASK)
                return;
            unsigned bit = 1u << (event->button - BTN_LEFT);
            if (pressed == ((server->pointer_grab_buttons & bit) != 0))
                return;
            wlr_seat_pointer_notify_clear_focus(seat);
            if (pressed && !x11_grab_active && window->focusable &&
                !x12_x11_has_wm(server->x11))
                x12_window_set_focus(server, window);
            if (pressed)
                server->pointer_grab_buttons |= bit;
            else
                server->pointer_grab_buttons &= ~bit;
            server->pointer_grab = server->pointer_grab_buttons || window->explicit_pointer_grab ? window : NULL;
            deliver_input(window, X12_POINTER_BUTTON, event->time_msec, event->button, pressed);
            if (!server->pointer_grab)
                x12_pointer_recheck(server, event->time_msec);
            return;
        }

        if (pressed && window && surface) {
            struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(seat);
            uint32_t modifiers = keyboard ? wlr_keyboard_get_modifiers(keyboard) : 0;
            if (!explicit_grab && (modifiers & WLR_MODIFIER_ALT) &&
                (event->button == BTN_LEFT || event->button == BTN_RIGHT) &&
                x12_window_begin_interactive(window,
                    event->button == BTN_LEFT ? 0 : WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT,
                    event->button))
                return;
            if (window->focusable)
                x12_window_focus(window);
            wlr_seat_pointer_notify_enter(seat, surface, sx, sy);
            server->pointer_grab_x = server->cursor->x - sx;
            server->pointer_grab_y = server->cursor->y - sy;
        } else {
            return;
        }
    }

    if (pressed == wayland_pressed ||
        (pressed && pointer->button_count == WLR_POINTER_BUTTONS_CAP))
        return;
    wlr_seat_pointer_notify_button(seat, event->time_msec, event->button, event->state);
    if (!pressed && !pointer->button_count)
        x12_pointer_motion(server, event->time_msec);
}

static void axis(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, axis);
    x12_screen_saver_set(server, false);
    struct wlr_pointer_axis_event *event = data;
    if (server->interactive_window)
        return;
    struct wlr_seat *seat = server->seat;
    if (!seat->pointer_state.button_count && !wlr_seat_pointer_has_grab(seat)) {
        struct wlr_surface *surface = NULL;
        double sx, sy;
        struct x12_window *window = server->pointer_grab;
        if (!window)
            window = window_at(server, &surface, &sx, &sy);
        if (window && window->input) {
            bool vertical = event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL;
            double *remainder = &server->scroll_remainder[vertical ? 0 : 1];
            if (!event->delta && !event->delta_discrete) {
                *remainder = 0;
                return;
            }
            /* Translate a wheel detent or about 15 units of smooth motion to one click. */
            *remainder += event->delta_discrete ?
                (double)event->delta_discrete / WLR_POINTER_AXIS_DISCRETE_STEP : event->delta / 15.0;
            if (*remainder > 32)
                *remainder = 32;
            else if (*remainder < -32)
                *remainder = -32;
            while (*remainder >= 1 || *remainder <= -1) {
                bool positive = *remainder > 0;
                uint32_t button = vertical ? (positive ? 5 : 4) : (positive ? 7 : 6);
                *remainder += positive ? -1 : 1;
                deliver_input(window, X12_POINTER_SCROLL, event->time_msec, button, true);
                deliver_input(window, X12_POINTER_SCROLL, event->time_msec, button, false);
            }
            return;
        }
    }
    server->scroll_remainder[0] = server->scroll_remainder[1] = 0;
    wlr_seat_pointer_notify_axis(server->seat, event->time_msec, event->orientation,
        event->delta, event->delta_discrete, event->source, event->relative_direction);
}

static void frame(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, frame);
    wlr_seat_pointer_notify_frame(server->seat);
    x12_x11_flush_input(server->x11);
    struct wlr_seat_client *target = server->seat->pointer_state.focused_client;
    if (target) wl_client_flush(target->client);
}

static void request_cursor(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, request_cursor);
    struct wlr_seat_pointer_request_set_cursor_event *event = data;
    if (server->seat->pointer_state.focused_client == event->seat_client) {
        forget_cursor_surface(server);
        server->cursor_name = NULL;
        server->cursor_surface = event->surface;
        if (event->surface) {
            server->cursor_surface_destroy.notify = cursor_surface_destroy;
            wl_signal_add(&event->surface->events.destroy, &server->cursor_surface_destroy);
        }
        wlr_cursor_set_surface(server->cursor, event->surface,
                               event->hotspot_x, event->hotspot_y);
    }
}

static int repeat_x11_key(void *data)
{
    struct x12_keyboard *keyboard = data;
    struct x12_server *server = keyboard->server;
    if (server->focused != keyboard->repeat_window || server->keyboard_grab ||
            wlr_seat_get_keyboard(server->seat) != keyboard->device ||
            (server->session && !server->session->active))
        return 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t time = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    deliver_input_event(server->focused, X12_KEYBOARD_KEY, time, keyboard->repeat_key, false, true);
    deliver_input_event(server->focused, X12_KEYBOARD_KEY, time, keyboard->repeat_key, true, true);
    x12_x11_flush_input(server->x11);
    wl_event_source_timer_update(keyboard->repeat_timer, 40);
    return 0;
}

static void dispatch_key(struct x12_keyboard *keyboard, struct wlr_keyboard_key_event *event)
{
    x12_screen_saver_set(keyboard->server, false);
    bool pressed = event->state == WL_KEYBOARD_KEY_STATE_PRESSED;
    uint32_t code = event->keycode;
    if (keyboard->repeat_timer && code == keyboard->repeat_key)
        wl_event_source_timer_update(keyboard->repeat_timer, 0);
    if (code == KEY_ENTER) {
        if (!pressed && keyboard->terminal_key) {
            keyboard->terminal_key = false;
            return;
        }
        uint32_t mods = wlr_keyboard_get_modifiers(keyboard->device);
        if (pressed && (mods & (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT | WLR_MODIFIER_CTRL | WLR_MODIFIER_SHIFT)) == WLR_MODIFIER_LOGO) {
            if (!keyboard->terminal_key)
                x12_terminal_open(keyboard->server);
            keyboard->terminal_key = true;
            return;
        }
    }
    if (!pressed && code < KEY_CNT && keyboard->vt_keys[code]) {
        keyboard->vt_keys[code] = false;
        return;
    }
    if (pressed && code < KEY_CNT && keyboard->server->session &&
        keyboard->device->xkb_state) {
        xkb_keysym_t sym = xkb_state_key_get_one_sym(keyboard->device->xkb_state, code + 8);
        unsigned vt = 0;
        if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
            vt = sym - XKB_KEY_XF86Switch_VT_1 + 1;
        } else {
            uint32_t modifiers = wlr_keyboard_get_modifiers(keyboard->device);
            const uint32_t chord = WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT;
            if ((modifiers & chord) == chord) {
                if (code >= KEY_F1 && code <= KEY_F10)
                    vt = code - KEY_F1 + 1;
                else if (code == KEY_F11 || code == KEY_F12)
                    vt = code == KEY_F11 ? 11 : 12;
            }
        }
        if (vt) {
            keyboard->vt_keys[code] = true;
            if (!x12_change_vt(keyboard->server, vt))
                wlr_log(WLR_ERROR, "Could not switch to VT %u", vt);
            return;
        }
    }
    wlr_seat_set_keyboard(keyboard->server->seat, keyboard->device);
    struct x12_window *window = keyboard->server->keyboard_grab;
    if (!window)
        window = keyboard->server->focused;
    if (!window && !keyboard->server->nested_wayland)
        window = x12_x11_root_input(keyboard->server->x11);
    if (window && window->input) {
        bool grabbed = keyboard->server->keyboard_grab != NULL;
        deliver_input(window, X12_KEYBOARD_KEY, event->time_msec, event->keycode,
                      event->state == WL_KEYBOARD_KEY_STATE_PRESSED);
        if (pressed && keyboard->repeat_timer && !grabbed &&
                !keyboard->server->keyboard_grab && window == keyboard->server->focused &&
                xkb_keymap_key_repeats(keyboard->device->keymap, code + 8)) {
            keyboard->repeat_window = window;
            keyboard->repeat_key = code;
            wl_event_source_timer_update(keyboard->repeat_timer, 600);
        }
        // A grab may start after the Wayland client saw a modifier press.
        if (!pressed && code < KEY_CNT && keyboard->wayland_keys[code]) {
            keyboard->wayland_keys[code] = false;
            wlr_seat_keyboard_notify_key(keyboard->server->seat, event->time_msec,
                                         code, event->state);
        }
        return;
    }
    if (pressed && window && x12_x11_bridge_key(window, event->time_msec, code))
        return;
    if (code < KEY_CNT)
        keyboard->wayland_keys[code] = pressed && keyboard->server->seat->keyboard_state.focused_surface;
    wlr_seat_keyboard_notify_key(keyboard->server->seat, event->time_msec,
                                 event->keycode, event->state);
}

static void flush_keyboard(struct x12_server *server)
{
    x12_x11_flush_input(server->x11);
    struct wlr_seat_client *target = server->seat->keyboard_state.focused_client;
    if (target) wl_client_flush(target->client);
}

static void key(struct wl_listener *listener, void *data)
{
    struct x12_keyboard *keyboard = wl_container_of(listener, keyboard, key);
    dispatch_key(keyboard, data);
    flush_keyboard(keyboard->server);
}

static void modifiers(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_keyboard *keyboard = wl_container_of(listener, keyboard, modifiers);
    struct wlr_keyboard_modifiers *state = &keyboard->device->modifiers;
    if (keyboard->device != &keyboard->local && wlr_backend_is_x11(keyboard->server->backend)) {
        // Xephyr can leave a lock key down when mirroring a host lock.
        // Preserve the lock without sending it as a held shortcut modifier.
        const char *const locks[] = { XKB_MOD_NAME_NUM, XKB_MOD_NAME_CAPS };
        for (size_t i = 0; i < sizeof(locks) / sizeof(locks[0]); ++i) {
            xkb_mod_index_t index = xkb_keymap_mod_get_index(keyboard->device->keymap, locks[i]);
            if (index < sizeof(xkb_mod_mask_t) * 8)
                state->depressed &= ~(state->locked & ((xkb_mod_mask_t)1 << index));
        }
    }
    wlr_seat_set_keyboard(keyboard->server->seat, keyboard->device);
    wlr_seat_keyboard_notify_modifiers(keyboard->server->seat, state);
    x12_x11_modifiers(keyboard->server->x11, state);
    flush_keyboard(keyboard->server);
}

static void keyboard_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_keyboard *keyboard = wl_container_of(listener, keyboard, destroy);
    struct x12_server *server = keyboard->server;
    bool active = wlr_seat_get_keyboard(server->seat) == keyboard->device;
    if (active) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint32_t time = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
        for (size_t i = 0; i < keyboard->device->num_keycodes; ++i) {
            uint32_t code = keyboard->device->keycodes[i];
            if (code < KEY_CNT && keyboard->wayland_keys[code])
                wlr_seat_keyboard_notify_key(server->seat, time, code, WL_KEYBOARD_KEY_STATE_RELEASED);
        }
        struct wlr_keyboard_modifiers cleared = {0};
        wlr_seat_keyboard_notify_modifiers(server->seat, &cleared);
        x12_x11_modifiers(server->x11, &cleared);
    }
    wl_list_remove(&keyboard->key.link);
    wl_list_remove(&keyboard->modifiers.link);
    wl_list_remove(&keyboard->destroy.link);
    wl_list_remove(&keyboard->link);
    if (wl_list_empty(&server->keyboards)) {
        if (active)
            wlr_seat_set_keyboard(server->seat, NULL);
    } else if (active) {
        struct x12_keyboard *next = wl_container_of(server->keyboards.next, next, link);
        wlr_seat_set_keyboard(server->seat, next->device);
    }
    update_seat_capabilities(server);
    if (keyboard->repeat_timer)
        wl_event_source_remove(keyboard->repeat_timer);
    if (keyboard->device == &keyboard->local) {
        wl_list_remove(&keyboard->physical.link);
        wlr_keyboard_finish(&keyboard->local);
    }
    free(keyboard);
}

/* A nested backend also sends the host's modifier mask before each key.
 * Once the guest has its own keymap, feed physical key transitions to a
 * local keyboard so the host cannot overwrite the guest's locked group. */
static void physical_key(struct wl_listener *listener, void *data)
{
    struct x12_keyboard *kb = wl_container_of(listener, kb, physical);
    struct wlr_keyboard_key_event event = *(struct wlr_keyboard_key_event *)data;
    event.update_state = true;
    wlr_keyboard_notify_key(kb->device, &event);
}

static bool configure_keyboard(struct x12_keyboard *kb, struct xkb_keymap *map)
{
    struct wlr_keyboard *host = kb->device;
    if (host == &kb->local || (!wlr_backend_is_x11(kb->server->backend) &&
                               !wlr_backend_is_wl(kb->server->backend)))
        return wlr_keyboard_set_keymap(host, map);

    static const struct wlr_keyboard_impl impl = {.name = "X12 keyboard"};
    wlr_keyboard_init(&kb->local, &impl, host->base.name);
    if (!wlr_keyboard_set_keymap(&kb->local, map)) {
        wlr_keyboard_finish(&kb->local);
        return false;
    }
    wlr_keyboard_set_repeat_info(&kb->local, host->repeat_info.rate, host->repeat_info.delay);
    for (size_t i = 0; i < host->num_keycodes; i++) {
        struct wlr_keyboard_key_event event = {.keycode = host->keycodes[i],
            .state = WL_KEYBOARD_KEY_STATE_PRESSED, .update_state = true};
        wlr_keyboard_notify_key(&kb->local, &event);
    }
    wl_list_remove(&kb->key.link);
    wl_list_remove(&kb->modifiers.link);
    kb->device = &kb->local;
    kb->physical.notify = physical_key;
    wl_signal_add(&host->events.key, &kb->physical);
    wl_signal_add(&kb->local.events.key, &kb->key);
    wl_signal_add(&kb->local.events.modifiers, &kb->modifiers);
    return true;
}

static void new_input(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, new_input);
    struct wlr_input_device *device = data;
    if (device->type == WLR_INPUT_DEVICE_POINTER) {
        struct x12_pointer *pointer = calloc(1, sizeof(*pointer));
        if (!pointer)
            return;
        pointer->server = server;
        pointer->destroy.notify = pointer_destroy;
        wl_signal_add(&device->events.destroy, &pointer->destroy);
        wlr_cursor_attach_input_device(server->cursor, device);
        server->pointer_count++;
        update_seat_capabilities(server);
        wlr_log(WLR_INFO, "Input pointer: %s", device->name);
        return;
    }
    if (device->type != WLR_INPUT_DEVICE_KEYBOARD)
        return;

    struct wlr_keyboard *wlr_keyboard = wlr_keyboard_from_input_device(device);
    struct xkb_keymap *configured = x12_x11_keymap(server->x11);
    if (!wlr_keyboard->keymap) {
        struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!context)
            return;
        struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, NULL, 0);
        bool ready = keymap && wlr_keyboard_set_keymap(wlr_keyboard, keymap);
        xkb_keymap_unref(keymap);
        xkb_context_unref(context);
        if (!ready)
            return;
    }

    struct x12_keyboard *keyboard = calloc(1, sizeof(*keyboard));
    if (!keyboard)
        return;
    keyboard->server = server;
    keyboard->device = wlr_keyboard;
    keyboard->repeat_timer = wl_event_loop_add_timer(
        wl_display_get_event_loop(server->display), repeat_x11_key, keyboard);
    keyboard->key.notify = key;
    keyboard->modifiers.notify = modifiers;
    keyboard->destroy.notify = keyboard_destroy;
    wl_list_insert(&server->keyboards, &keyboard->link);
    wl_signal_add(&wlr_keyboard->events.key, &keyboard->key);
    wl_signal_add(&wlr_keyboard->events.modifiers, &keyboard->modifiers);
    wl_signal_add(&device->events.destroy, &keyboard->destroy);
    wlr_keyboard_set_repeat_info(wlr_keyboard, 25, 600);
    if (configured && !configure_keyboard(keyboard, configured))
        wlr_log(WLR_ERROR, "Could not apply the XKB keymap to %s", device->name);
    wlr_seat_set_keyboard(server->seat, keyboard->device);
    update_seat_capabilities(server);
    wlr_log(WLR_INFO, "Input keyboard: %s", device->name);
    if (server->focused)
        x12_window_focus(server->focused);
}

static void request_selection(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, request_selection);
    struct wlr_seat_request_set_selection_event *event = data;
    wlr_seat_set_selection(server->seat, event->source, event->serial);
}

static void request_primary_selection(struct wl_listener *listener, void *data)
{
    struct x12_server *server =
        wl_container_of(listener, server, request_primary_selection);
    struct wlr_seat_request_set_primary_selection_event *event = data;
    wlr_seat_set_primary_selection(server->seat, event->source, event->serial);
}

static void session_input_active(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, session_input_active);
    if (server->session->active) {
        x12_pointer_motion(server, 0);
        wlr_seat_pointer_notify_frame(server->seat);
        if (server->focused)
            x12_window_set_focus(server, server->focused);
        return;
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t time = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    wlr_seat_pointer_end_grab(server->seat);
    struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
    for (size_t i = pointer->button_count; i > 0; --i)
        wlr_seat_pointer_notify_button(server->seat, time,
            pointer->buttons[i - 1], WL_POINTER_BUTTON_STATE_RELEASED);
    wlr_seat_pointer_notify_frame(server->seat);
    wlr_seat_pointer_notify_clear_focus(server->seat);
    server->pointer_grab_buttons = 0;
    x12_x11_reset_grabs(server->x11);
    server->pointer_grab = NULL;
    x12_window_end_interactive(server);
}

bool x12_input_set_keymap(struct x12_server *server, struct xkb_keymap *map)
{
    struct x12_keyboard *kb;
    struct wlr_keyboard *active = wlr_seat_get_keyboard(server->seat);
    wl_list_for_each(kb, &server->keyboards, link) {
        bool selected = kb->device == active;
        if (!configure_keyboard(kb, map)) return false;
        if (selected) active = kb->device;
    }
    if (active) {
        wlr_seat_set_keyboard(server->seat, active);
        wlr_seat_keyboard_notify_modifiers(server->seat, &active->modifiers);
        x12_x11_modifiers(server->x11, &active->modifiers);
    }
    return true;
}

bool x12_input_init(struct x12_server *server)
{
    server->capture_scale = 1.0;
    const char *scale = getenv("X12_CAPTURE_SCALE");
    if (scale && *scale) {
        char *end;
        double value = strtod(scale, &end);
        if (!*end && value >= 0.1 && value <= 10.0)
            server->capture_scale = value;
        else
            wlr_log(WLR_ERROR, "%s", "Invalid X12_CAPTURE_SCALE, expected 0.1 to 10");
    }
    wl_list_init(&server->keyboards);
    server->seat = wlr_seat_create(server->display, server->session ? server->session->seat : "seat0");
    server->cursor = wlr_cursor_create();
    server->cursor_manager = wlr_xcursor_manager_create(NULL, 24);
    server->relative_pointer = wlr_relative_pointer_manager_v1_create(server->display);
    server->constraints = wlr_pointer_constraints_v1_create(server->display);
    if (!server->relative_pointer || !server->constraints || !server->seat || !server->cursor || !server->cursor_manager ||
        !wlr_data_device_manager_create(server->display) ||
        !wlr_primary_selection_v1_device_manager_create(server->display))
        return false;

    wlr_cursor_attach_output_layout(server->cursor, server->layout);
    set_cursor(server, "default");
    update_seat_capabilities(server);

    if (server->session) {
        server->session_input_active.notify = session_input_active;
        wl_signal_add(&server->session->events.active, &server->session_input_active);
    }
    server->new_constraint.notify = new_constraint;
    server->pointer_focus.notify = pointer_focus;
    server->constraint_keyboard_focus.notify = keyboard_focus;
    wl_signal_add(&server->seat->keyboard_state.events.focus_change, &server->constraint_keyboard_focus);
    server->constraint_destroy.notify = constraint_destroy;
    server->constraint_region.notify = constraint_region;
    wl_signal_add(&server->constraints->events.new_constraint, &server->new_constraint);
    wl_signal_add(&server->seat->pointer_state.events.focus_change, &server->pointer_focus);
    server->new_input.notify = new_input;
    server->motion.notify = motion;
    server->absolute.notify = absolute;
    server->button.notify = button;
    server->axis.notify = axis;
    server->frame.notify = frame;
    server->request_cursor.notify = request_cursor;
    server->request_selection.notify = request_selection;
    server->request_primary_selection.notify = request_primary_selection;
    wl_signal_add(&server->backend->events.new_input, &server->new_input);
    wl_signal_add(&server->cursor->events.motion, &server->motion);
    wl_signal_add(&server->cursor->events.motion_absolute, &server->absolute);
    wl_signal_add(&server->cursor->events.button, &server->button);
    wl_signal_add(&server->cursor->events.axis, &server->axis);
    wl_signal_add(&server->cursor->events.frame, &server->frame);
    wl_signal_add(&server->seat->events.request_set_cursor, &server->request_cursor);
    wl_signal_add(&server->seat->events.request_set_selection, &server->request_selection);
    wl_signal_add(&server->seat->events.request_set_primary_selection,
                  &server->request_primary_selection);
    return true;
}
