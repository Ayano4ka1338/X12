#define _POSIX_C_SOURCE 200809L
#include "../output/scene.h"
#include "../core/window.h"
#include "pointer.h"
#include "keyboard.h"
#include <string.h>
#include "../output/fbdev.h"
#include "../x11/server.h"
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <time.h>
#include <wlr/backend/session.h>
#include "../output/parent.h"
#include <wlr/types/wlr_pointer.h>
#include "../wayland/pointer.h"
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_compositor.h>
#include "../input/seat.h"
#include <wlr/util/log.h>
#include <wlr/util/edges.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon-names.h>

enum key_route { KEY_UP_STATE, KEY_CONSUMED, KEY_X11, KEY_WAYLAND };

struct x12_keyboard {
    struct x12_server *server;
    struct wlr_keyboard *device;
    struct wl_list link;
    struct wl_listener key, modifiers, destroy;
    uint8_t keys[KEY_CNT];
    struct wl_event_source *repeat_timer;
    struct x12_window *repeat_window;
    uint32_t repeat_key;
};

struct x12_pointer {
    struct x12_server *server;
    struct wl_listener motion, absolute, button, axis, frame, destroy;
    struct wl_list link;
    bool down[KEY_CNT];
};

/* Old wl_pointer and wl_keyboard objects stay releasable, but must
 * never receive events again after their capability is withdrawn. */
static void retire_bindings(struct wl_list *resources)
{
    struct wl_resource *res, *tmp;
    wl_resource_for_each_safe(res, tmp, resources) {
        wl_resource_set_user_data(res, NULL);
        wl_list_remove(wl_resource_get_link(res));
        wl_list_init(wl_resource_get_link(res));
    }
}

static void update_seat_capabilities(struct x12_server *server)
{
    struct wlr_seat *seat = server->seat;
    uint32_t caps = 0;
    if (!wl_list_empty(&server->pointers) || !server->session)
        caps |= WL_SEAT_CAPABILITY_POINTER;
    if (!wl_list_empty(&server->keyboards))
        caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    if (caps == seat->capabilities) return;

    uint32_t removed = seat->capabilities & ~caps;
    if (removed & WL_SEAT_CAPABILITY_POINTER) {
        x12_seat_cancel_pointer_grab(seat);
        x12_seat_pointer_focus(seat, NULL, 0, 0);
    }
    seat->capabilities = caps;
    seat->accumulated_capabilities |= caps;
    struct wlr_seat_client *client;
    wl_list_for_each(client, &seat->clients, link) {
        if (removed & WL_SEAT_CAPABILITY_POINTER) retire_bindings(&client->pointers);
        if (removed & WL_SEAT_CAPABILITY_KEYBOARD) retire_bindings(&client->keyboards);
        struct wl_resource *res;
        wl_resource_for_each(res, &client->resources)
            wl_seat_send_capabilities(res, caps);
    }
}

/* Two mice holding the same button form one logical press. */
static bool other_button_down(struct x12_pointer *input, uint32_t code)
{
    struct x12_pointer *other;
    wl_list_for_each(other, &input->server->pointers, link)
        if (other != input && other->down[code]) return true;
    return false;
}

static void pointer_destroy(struct wl_listener *listener, void *data)
{
    struct x12_pointer *pointer = wl_container_of(listener, pointer, destroy);
    wl_list_remove(&pointer->motion.link);
    wl_list_remove(&pointer->absolute.link);
    wl_list_remove(&pointer->button.link);
    wl_list_remove(&pointer->axis.link);
    wl_list_remove(&pointer->frame.link);
    wl_list_remove(&pointer->destroy.link);
    struct x12_server *server = pointer->server;
    if (server->absolute_device == data) server->absolute_device = NULL;
    wl_list_remove(&pointer->link);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t time = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    bool released = false;
    for (unsigned code = 0; code < KEY_CNT; ++code) {
        if (!pointer->down[code] || other_button_down(pointer, code)) continue;
        if (server->drag && code == server->seat->pointer_state.grab_button)
            x12_drag_end(server, false);
        x12_pointer_button(server, time, code, false);
        released = true;
    }
    if (released) x12_pointer_frame(server);
    update_seat_capabilities(server);
    free(pointer);
}

static struct x12_window *window_at(struct x12_server *server,
                                    struct wlr_surface **surface,
                                    double *sx, double *sy)
{
    struct wlr_scene_node *node = x12_scene_hit(
        &server->scene->tree.node, server->drag_icon, server->cursor.x, server->cursor.y, sx, sy);
    if (!node)
        return server->nested_wayland ? NULL : x12_x11_root_input(server->x11);
    struct wlr_scene_buffer *scene_buffer = NULL;
    if (node->type == WLR_SCENE_NODE_BUFFER) {
        scene_buffer = wl_container_of(node, scene_buffer, node);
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

/* Use one key set for Wayland focus changes and X11 QueryKeymap.
 * Compositor shortcuts are not part of the client's pressed keys. */
size_t x12_pressed_keys(struct x12_server *server, uint32_t *keys, size_t capacity)
{
    bool seen[KEY_CNT] = {0};
    size_t count = 0;
    struct x12_keyboard *kb;
    wl_list_for_each(kb, &server->keyboards, link) {
        for (size_t i = 0; i < kb->device->num_keycodes; ++i) {
            uint32_t code = kb->device->keycodes[i];
            if (code >= KEY_CNT || seen[code] || kb->keys[code] <= KEY_CONSUMED) continue;
            if (count == capacity) return count;
            keys[count++] = code;
            seen[code] = true;
        }
    }
    return count;
}

/* A held modifier affects the whole seat. Locks and layout belong to
 * the selected keyboard. Translate held bits by name across keymaps. */
static void publish_modifiers(struct x12_server *server)
{
    struct wlr_keyboard *active = server->seat->keyboard_state.keyboard;
    struct wlr_keyboard_modifiers mods = {0};
    if (active) {
        mods = active->modifiers;
        struct x12_keyboard *kb;
        wl_list_for_each(kb, &server->keyboards, link) {
            struct wlr_keyboard *other = kb->device;
            if (other == active || !other->modifiers.depressed) continue;
            mods.depressed |= x12_remap_modifiers(other->keymap, active->keymap,
                                                   other->modifiers.depressed);
        }
    }
    server->modifiers = mods;
    x12_seat_modifiers(server->seat, &mods);
    x12_x11_modifiers(server->x11, &mods);
}

static uint32_t shortcut_modifiers(struct x12_server *server)
{
    struct wlr_keyboard *kb = server->seat->keyboard_state.keyboard;
    return kb ? x12_modifier_mask(kb, server->modifiers.depressed | server->modifiers.latched) : 0;
}

static void deliver_input_event(struct x12_window *window, enum x12_input_kind kind,
                                uint32_t time, uint32_t code, bool pressed, bool repeat)
{
    const struct x12_input_event event = {
        .kind = kind,
        .time = time,
        .code = code,
        .pressed = pressed,
        .repeat = repeat,
        .modifiers = x12_event_modifiers(&window->server->modifiers),
    };
    window->input(window, &event);
}

static void deliver_input(struct x12_window *window, enum x12_input_kind kind,
                          uint32_t time, uint32_t code, bool pressed)
{
    deliver_input_event(window, kind, time, code, pressed, false);
}

void x12_update_cursor(struct x12_server *server)
{
    struct x12_window *window = server->pointer_grab ? server->pointer_grab : server->pointer_hover;
    if (window && window->input) {
        const char *name = x12_x11_frame_cursor(window);
        if (!name)
            name = window->grab_cursor_name ? window->grab_cursor_name : window->cursor_name;
        x12_cursor_set_name(server, name ? name : "default");
    } else if (!server->seat->pointer_state.focused_surface) {
        x12_cursor_set_name(server, "default");
    }
}

static void update_hover(struct x12_server *server, struct x12_window *window, uint32_t time)
{
    if ((server->pointer_grab && !x12_x11_owner_events(server->pointer_grab)) ||
        x12_pointer_grabbed(server->seat))
        return;
    if (window && window->x11_proxy)
        window = x12_x11_proxy_view(window);
    struct x12_window *hover = window && window->input ? window : NULL;
    if (hover == server->pointer_hover)
        return;
    uint32_t mods = x12_event_modifiers(&server->modifiers);
    x12_x11_crossing(server->pointer_hover, hover, time, mods);
    server->pointer_hover = hover;
    memset(server->scroll, 0, sizeof(server->scroll));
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
    if (server->pointer_grab || x12_pointer_grabbed(server->seat))
        return;
    if (surface) {
        /* Establish focus when the scene changes, before the next physical
         * motion. A nested compositor consumes enter and motion separately. */
        x12_seat_pointer_focus(server->seat, surface, sx, sy);
        x12_seat_motion(server, time, sx, sy);
    } else {
        x12_seat_pointer_focus(server->seat, NULL, 0, 0);
        x12_update_cursor(server);
    }
    x12_seat_frame(server);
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
    if (server->drag) {
        struct wlr_surface *surface = NULL;
        double sx = 0, sy = 0;
        window_at(server, &surface, &sx, &sy);
        x12_drag_motion(server, surface, sx, sy, time);
        return;
    }
    if (pointer->button_count && !x12_pointer_grabbed(server->seat)) {
        if (pointer->focused_surface) {
            x12_seat_motion(server, time,
                server->cursor.x - server->pointer_grab_x,
                server->cursor.y - server->pointer_grab_y);
        }
        return;
    }
    struct wlr_surface *surface = NULL;
    double sx, sy;
    struct x12_window *window = window_at(server, &surface, &sx, &sy);
    update_hover(server, window, time);
    if (server->pointer_grab)
        window = server->pointer_grab;
    if (window && window->input && !x12_pointer_grabbed(server->seat)) {
        x12_seat_pointer_focus(server->seat, NULL, 0, 0);
        x12_update_cursor(server);
        deliver_input(window, X12_POINTER_MOTION, time, 0, false);
    } else if (surface) {
        x12_seat_pointer_focus(server->seat, surface, sx, sy);
        x12_seat_motion(server, time, sx, sy);
    } else {
        x12_seat_pointer_focus(server->seat, NULL, 0, 0);
        x12_cursor_set_name(server, "default");
    }
}

static void pointer_focus(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, pointer_focus);
    server->pointer_frame_pending = false;
    server->axis_sources = 0;
    memset(server->legacy_wheel, 0, sizeof(server->legacy_wheel));
    x12_constraint_update(server);
}

static void keyboard_focus(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, constraint_keyboard_focus);
    x12_constraint_update(server);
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
    return x12_relative_subscribed(server, client);
}

static void move_pointer(struct x12_server *server, const void *device,
                         uint32_t time, double dx, double dy, double raw_x, double raw_y)
{
    struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
    double rel_x = server->absolute_device == device ? raw_x : dx;
    double rel_y = server->absolute_device == device ? raw_y : dy;
    if (pointer->focused_surface && !server->pointer_grab) {
        /* Sway reports surface positions back to our X11 bridge, which
         * cannot recover device counts from clipped absolute coordinates. */
        if (server->focused && server->focused->nested_output &&
            server->focused->surface == pointer->focused_surface && !server->constraint &&
            x12_x11_export_motion(server->x11, time, rel_x, rel_y, raw_x, raw_y)) {
            x12_screen_saver_set(server, false);
            return;
        }
        bool nested = nested_relative_pointer(server);
        /* The child compositor owns the game's lock. It hides the host
         * cursor by detaching its buffer, without locking our wl_pointer.
         * Cursor hiding also occurs during typing. Keep the local position
         * in sync without dispatching a second motion to the child. */
        bool captured = nested && !server->cursor_name &&
            (!server->cursor_surface || !server->cursor_surface->buffer);
        bool locked = x12_pointer_locked(server);
        if (captured || locked) {
            /* Locked clients may read either pair. Keep both in device counts. */
            raw_x *= server->capture_scale;
            raw_y *= server->capture_scale;
            rel_x = raw_x;
            rel_y = raw_y;
        }
        if (!nested || captured || server->constraint)
            x12_relative_motion(server, (uint64_t)time * 1000, rel_x, rel_y, raw_x, raw_y);
        if (captured && !server->constraint) {
            x12_cursor_move_focused(server, dx, dy);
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
        x12_constraint_update(server);
    if (!x12_constrain_motion(server, &dx, &dy)) {
        x12_screen_saver_set(server, false);
        return;
    }
    x12_cursor_warp(server, server->cursor.x + dx, server->cursor.y + dy);
    x12_pointer_motion(server, time);
    if (pointer->focused_surface && !server->constraint)
        x12_constraint_update(server);
}

static void motion(struct wl_listener *listener, void *data)
{
    struct x12_pointer *input = wl_container_of(listener, input, motion);
    struct x12_server *server = input->server;
    struct wlr_pointer_motion_event *event = data;
    if (server->absolute_device == &event->pointer->base)
        server->absolute_device = NULL;
    move_pointer(server, &event->pointer->base, event->time_msec, event->delta_x,
                 event->delta_y, event->unaccel_dx, event->unaccel_dy);
}

static void absolute(struct wl_listener *listener, void *data)
{
    struct x12_pointer *input = wl_container_of(listener, input, absolute);
    struct x12_server *server = input->server;
    struct wlr_pointer_motion_absolute_event *event = data;
    double x, y;
    if (!x12_cursor_absolute(server, event->pointer, event->x, event->y, &x, &y)) return;
    x12_pointer_absolute(server, &event->pointer->base, event->time_msec, x, y);
}

void x12_pointer_absolute(struct x12_server *server, const void *device,
                          uint32_t time, double x, double y)
{
    /* Nested backends report host positions even when our cursor is locked. */
    double dx = x - server->cursor.x, dy = y - server->cursor.y;
    double raw_x = dx, raw_y = dy;
    if (server->absolute_device == device) {
        raw_x = x - server->absolute_x;
        raw_y = y - server->absolute_y;
    }
    server->absolute_device = device;
    server->absolute_x = x;
    server->absolute_y = y;
    move_pointer(server, device, time, dx, dy, raw_x, raw_y);
}

static void button(struct wl_listener *listener, void *data)
{
    struct x12_pointer *input = wl_container_of(listener, input, button);
    struct x12_server *server = input->server;
    struct wlr_pointer_button_event *event = data;
    uint32_t code = event->button;
    bool down = event->state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (code >= KEY_CNT || input->down[code] == down) return;
    input->down[code] = down;
    if (!other_button_down(input, code))
        x12_pointer_button(server, event->time_msec, code, down);
}

void x12_pointer_button(struct x12_server *server, uint32_t time, uint32_t code, bool pressed)
{
    x12_screen_saver_set(server, false);
    struct wlr_seat *seat = server->seat;
    struct wlr_seat_pointer_state *pointer = &seat->pointer_state;
    bool explicit_grab = x12_pointer_grabbed(seat);
    bool x11_grab_active = server->pointer_grab != NULL;
    if (server->interactive_window || server->interactive_button) {
        bool ends = !pressed && code == server->interactive_button;
        if (!pressed)
            x12_seat_button(server, time, code, pressed);
        if (ends) {
            x12_window_end_interactive(server);
            x12_pointer_motion(server, time);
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
            if (code < BTN_LEFT || code > BTN_TASK)
                return;
            unsigned bit = 1u << (code - BTN_LEFT);
            if (pressed == ((server->pointer_grab_buttons & bit) != 0))
                return;
            x12_seat_pointer_focus(seat, NULL, 0, 0);
            if (pressed && !x11_grab_active && window->focusable &&
                !x12_x11_has_wm(server->x11))
                x12_window_set_focus(server, window);
            if (pressed)
                server->pointer_grab_buttons |= bit;
            else
                server->pointer_grab_buttons &= ~bit;
            server->pointer_grab = server->pointer_grab_buttons || window->explicit_pointer_grab ? window : NULL;
            deliver_input(window, X12_POINTER_BUTTON, time, code, pressed);
            if (!server->pointer_grab)
                x12_pointer_recheck(server, time);
            return;
        }

        if (pressed && window && surface) {
            uint32_t modifiers = shortcut_modifiers(server);
            if (!explicit_grab && (modifiers & WLR_MODIFIER_ALT) &&
                (code == BTN_LEFT || code == BTN_RIGHT) &&
                x12_window_begin_interactive(window,
                    code == BTN_LEFT ? 0 : WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT,
                    code))
                return;
            if (window->focusable)
                x12_window_focus(window);
            x12_seat_pointer_focus(seat, surface, sx, sy);
            server->pointer_grab_x = server->cursor.x - sx;
            server->pointer_grab_y = server->cursor.y - sy;
        } else {
            return;
        }
    }

    bool drop = server->drag && !pressed && code == pointer->grab_button;
    x12_seat_button(server, time, code, pressed);
    if (drop) x12_drag_end(server, true);
    if (!pressed && !pointer->button_count)
        x12_pointer_motion(server, time);
}

static void axis(struct wl_listener *listener, void *data)
{
    struct x12_pointer *input = wl_container_of(listener, input, axis);
    struct x12_server *server = input->server;
    struct wlr_pointer_axis_event *event = data;
    x12_pointer_axis(server, event->time_msec, event->orientation, event->delta,
                     event->delta_discrete, event->source, event->relative_direction);
}

void x12_pointer_axis(struct x12_server *server, uint32_t time, unsigned orientation,
                      double delta, int discrete, unsigned source, unsigned direction)
{
    if (orientation > WL_POINTER_AXIS_HORIZONTAL_SCROLL) return;
    x12_screen_saver_set(server, false);
    if (server->interactive_window)
        return;
    struct wlr_seat *seat = server->seat;
    if (!seat->pointer_state.button_count && !x12_pointer_grabbed(seat)) {
        struct wlr_surface *surface = NULL;
        double sx, sy;
        struct x12_window *window = server->pointer_grab;
        if (!window)
            window = window_at(server, &surface, &sx, &sy);
        if (window && window->input) {
            int clicks = x12_scroll_clicks(&server->scroll[orientation], delta, discrete);
            uint32_t button = 4 + 2 * orientation + (clicks > 0);
            for (int i = 0; i < abs(clicks); ++i) {
                deliver_input(window, X12_POINTER_SCROLL, time, button, true);
                deliver_input(window, X12_POINTER_SCROLL, time, button, false);
            }
            return;
        }
    }
    memset(server->scroll, 0, sizeof(server->scroll));
    x12_seat_axis(server, time, orientation,
        delta, discrete, source, direction);
}

static void frame(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_pointer *input = wl_container_of(listener, input, frame);
    x12_pointer_frame(input->server);
}

void x12_pointer_frame(struct x12_server *server)
{
    x12_seat_frame(server);
    x12_x11_flush_input(server->x11);
    struct wlr_seat_client *target = server->seat->pointer_state.focused_client;
    if (target) wl_client_flush(target->client);
}

static void request_cursor(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, request_cursor);
    struct wlr_seat_pointer_request_set_cursor_event *event = data;
    if (server->seat->pointer_state.focused_client == event->seat_client) {
        x12_cursor_set_surface(server, event->surface, event->hotspot_x, event->hotspot_y);
    }
}

static int repeat_x11_key(void *data)
{
    struct x12_keyboard *keyboard = data;
    struct x12_server *server = keyboard->server;
    int32_t rate = keyboard->device->repeat_info.rate;
    if (rate <= 0 || server->focused != keyboard->repeat_window || server->keyboard_grab ||
            server->seat->keyboard_state.keyboard != keyboard->device ||
            (server->session && !server->session->active))
        return 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t time = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    deliver_input_event(server->focused, X12_KEYBOARD_KEY, time, keyboard->repeat_key, false, true);
    deliver_input_event(server->focused, X12_KEYBOARD_KEY, time, keyboard->repeat_key, true, true);
    x12_x11_flush_input(server->x11);
    wl_event_source_timer_update(keyboard->repeat_timer, rate >= 1000 ? 1 : (1000 + rate / 2) / rate);
    return 0;
}

static struct x12_window *keyboard_target(struct x12_server *server)
{
    /* The nested seat delivers keys to exported surfaces. Applying the
     * X11 grab before that would also capture unrelated Wayland clients. */
    if (!server->nested_wayland && server->keyboard_grab) return server->keyboard_grab;
    if (server->focused) return server->focused;
    return server->nested_wayland || !server->x11 ? NULL : x12_x11_root_input(server->x11);
}

/* A seat exposes one logical key even if two keyboards hold it. Remember
 * the original route until the last release, including a device removal. */
static enum key_route other_key(struct x12_keyboard *keyboard, uint32_t code)
{
    struct x12_keyboard *other;
    wl_list_for_each(other, &keyboard->server->keyboards, link)
        if (other != keyboard && other->keys[code]) return other->keys[code];
    return KEY_UP_STATE;
}

static void release_key(struct x12_keyboard *keyboard, uint32_t time, uint32_t code)
{
    enum key_route route = keyboard->keys[code];
    keyboard->keys[code] = KEY_UP_STATE;
    if (route == KEY_UP_STATE || route == KEY_CONSUMED || other_key(keyboard, code)) return;
    struct x12_server *server = keyboard->server;
    struct x12_window *window = keyboard_target(server);
    if (window && window->input)
        deliver_input(window, X12_KEYBOARD_KEY, time, code, false);
    /* A grab may start after the Wayland client saw a modifier press. */
    if (route == KEY_WAYLAND || !window || !window->input)
        x12_seat_key(server->seat, time, code, WL_KEYBOARD_KEY_STATE_RELEASED);
}

static void dispatch_key(struct x12_keyboard *keyboard, struct wlr_keyboard_key_event *event)
{
    uint32_t code = event->keycode;
    if (code >= KEY_CNT) return;
    x12_screen_saver_set(keyboard->server, false);
    if (event->state == WL_KEYBOARD_KEY_STATE_RELEASED) {
        if (keyboard->repeat_timer && code == keyboard->repeat_key)
            wl_event_source_timer_update(keyboard->repeat_timer, 0);
        release_key(keyboard, event->time_msec, code);
        return;
    }
    if (keyboard->keys[code]) return;
    keyboard->keys[code] = other_key(keyboard, code);
    if (keyboard->keys[code]) return;
    if (keyboard->server->seat->keyboard_state.keyboard != keyboard->device) {
        x12_seat_select_keyboard(keyboard->server->seat, keyboard->device);
        publish_modifiers(keyboard->server);
    }
    keyboard->keys[code] = KEY_CONSUMED;
    if (code == KEY_ESC && keyboard->server->drag) {
        x12_drag_end(keyboard->server, false);
        return;
    }
    if (code == KEY_ENTER) {
        uint32_t mods = shortcut_modifiers(keyboard->server);
        if ((mods & (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT | WLR_MODIFIER_CTRL | WLR_MODIFIER_SHIFT)) == WLR_MODIFIER_LOGO) {
            x12_terminal_open(keyboard->server);
            return;
        }
    }
    if (keyboard->server->session && keyboard->device->xkb_state) {
        xkb_keysym_t sym = xkb_state_key_get_one_sym(keyboard->device->xkb_state, code + 8);
        unsigned vt = 0;
        if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
            vt = sym - XKB_KEY_XF86Switch_VT_1 + 1;
        } else {
            uint32_t modifiers = shortcut_modifiers(keyboard->server);
            const uint32_t chord = WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT;
            if ((modifiers & chord) == chord) {
                if (code >= KEY_F1 && code <= KEY_F10)
                    vt = code - KEY_F1 + 1;
                else if (code == KEY_F11 || code == KEY_F12)
                    vt = code == KEY_F11 ? 11 : 12;
            }
        }
        if (vt) {
            if (!x12_change_vt(keyboard->server, vt))
                wlr_log(WLR_ERROR, "Could not switch to VT %u", vt);
            return;
        }
    }
    struct x12_window *window = keyboard_target(keyboard->server);
    if (window && window->input) {
        keyboard->keys[code] = KEY_X11;
        bool grabbed = keyboard->server->keyboard_grab != NULL;
        deliver_input(window, X12_KEYBOARD_KEY, event->time_msec, code, true);
        if (keyboard->repeat_timer && keyboard->device->repeat_info.rate > 0 && !grabbed &&
                !keyboard->server->keyboard_grab && window == keyboard->server->focused &&
                xkb_keymap_key_repeats(keyboard->device->keymap, code + 8)) {
            keyboard->repeat_window = window;
            keyboard->repeat_key = code;
            int32_t delay = keyboard->device->repeat_info.delay;
            wl_event_source_timer_update(keyboard->repeat_timer, delay > 0 ? delay : 1);
        }
        return;
    }
    if (window && x12_x11_bridge_key(window, event->time_msec, code)) {
        keyboard->keys[code] = KEY_X11;
        return;
    }
    keyboard->keys[code] = KEY_WAYLAND;
    x12_seat_key(keyboard->server->seat, event->time_msec, code, event->state);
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
    if (keyboard->server->parent && !keyboard->server->parent->local_keymap &&
        !keyboard->server->parent->wayland) {
        // Xephyr can leave a lock key down when mirroring a host lock.
        // Preserve the lock without sending it as a held shortcut modifier.
        const char *const locks[] = { XKB_MOD_NAME_NUM, XKB_MOD_NAME_CAPS };
        for (size_t i = 0; i < sizeof(locks) / sizeof(locks[0]); ++i) {
            xkb_mod_index_t index = xkb_keymap_mod_get_index(keyboard->device->keymap, locks[i]);
            if (index < sizeof(xkb_mod_mask_t) * 8)
                state->depressed &= ~(state->locked & ((xkb_mod_mask_t)1 << index));
        }
    }
    x12_seat_select_keyboard(keyboard->server->seat, keyboard->device);
    publish_modifiers(keyboard->server);
    flush_keyboard(keyboard->server);
}

static void keyboard_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_keyboard *keyboard = wl_container_of(listener, keyboard, destroy);
    struct x12_server *server = keyboard->server;
    bool active = server->seat->keyboard_state.keyboard == keyboard->device;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t time = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    for (unsigned code = 0; code < KEY_CNT; ++code)
        if (keyboard->keys[code]) release_key(keyboard, time, code);
    wl_list_remove(&keyboard->key.link);
    wl_list_remove(&keyboard->modifiers.link);
    wl_list_remove(&keyboard->destroy.link);
    wl_list_remove(&keyboard->link);
    if (active) {
        x12_seat_select_keyboard(server->seat, NULL);
        if (!wl_list_empty(&server->keyboards)) {
            struct x12_keyboard *next = wl_container_of(server->keyboards.next, next, link);
            x12_seat_select_keyboard(server->seat, next->device);
        }
    }
    publish_modifiers(server);
    update_seat_capabilities(server);
    if (keyboard->repeat_timer)
        wl_event_source_remove(keyboard->repeat_timer);
    free(keyboard);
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
        struct wlr_pointer *device_pointer = wl_container_of(device, device_pointer, base);
        pointer->motion.notify = motion;
        wl_signal_add(&device_pointer->events.motion, &pointer->motion);
        pointer->absolute.notify = absolute;
        wl_signal_add(&device_pointer->events.motion_absolute, &pointer->absolute);
        pointer->button.notify = button;
        wl_signal_add(&device_pointer->events.button, &pointer->button);
        pointer->axis.notify = axis;
        wl_signal_add(&device_pointer->events.axis, &pointer->axis);
        pointer->frame.notify = frame;
        wl_signal_add(&device_pointer->events.frame, &pointer->frame);
        wl_list_insert(&server->pointers, &pointer->link);
        update_seat_capabilities(server);
        wlr_log(WLR_INFO, "Input pointer: %s", device->name);
        return;
    }
    if (device->type != WLR_INPUT_DEVICE_KEYBOARD)
        return;

    struct wlr_keyboard *wlr_keyboard = wl_container_of(device, wlr_keyboard, base);
    struct xkb_keymap *configured = x12_x11_keymap(server->x11);
    if (configured) {
        if (!x12_keyboard_map(&wlr_keyboard, 1, configured)) {
            wlr_log(WLR_ERROR, "Could not apply the XKB keymap to %s", device->name);
            return;
        }
        if (server->parent) server->parent->local_keymap = true;
    } else if (!wlr_keyboard->keymap) {
        struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        if (!context)
            return;
        struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, NULL, 0);
        bool ready = keymap && x12_keyboard_map(&wlr_keyboard, 1, keymap);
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
    if (!server->parent) x12_keyboard_repeat(wlr_keyboard, 25, 600);
    if (!server->seat->keyboard_state.keyboard) {
        x12_seat_select_keyboard(server->seat, keyboard->device);
        publish_modifiers(server);
    }
    update_seat_capabilities(server);
    wlr_log(WLR_INFO, "Input keyboard: %s", device->name);
}

static void session_input_active(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, session_input_active);
    if (server->session->active) {
        x12_pointer_motion(server, 0);
        x12_seat_frame(server);
        if (server->focused)
            x12_window_set_focus(server, server->focused);
        return;
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t time = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    struct x12_pointer *input;
    wl_list_for_each(input, &server->pointers, link) memset(input->down, 0, sizeof(input->down));
    x12_drag_end(server, false);
    x12_seat_cancel_pointer_grab(server->seat);
    struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
    for (size_t i = pointer->button_count; i > 0; --i)
        x12_seat_button(server, time, pointer->buttons[i - 1], false);
    x12_seat_frame(server);
    x12_seat_pointer_focus(server->seat, NULL, 0, 0);
    server->pointer_grab_buttons = 0;
    x12_x11_reset_grabs(server->x11);
    server->pointer_grab = NULL;
    x12_window_end_interactive(server);
}

bool x12_input_set_keymap(struct x12_server *server, struct xkb_keymap *map)
{
    struct x12_keyboard *kb;
    struct wlr_keyboard *active = server->seat->keyboard_state.keyboard;
    size_t count = wl_list_length(&server->keyboards);
    if (!count) return true;
    struct wlr_keyboard **devices = calloc(count, sizeof(*devices));
    if (!devices) return false;
    size_t i = 0;
    wl_list_for_each(kb, &server->keyboards, link) devices[i++] = kb->device;
    bool ok = x12_keyboard_map(devices, count, map);
    free(devices);
    if (!ok) return false;
    if (server->parent) server->parent->local_keymap = true;
    if (active) publish_modifiers(server);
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
    wl_list_init(&server->pointers);
    wl_list_init(&server->keyboards);
    server->seat = wlr_seat_create(server->display, server->session ? server->session->seat : "seat0");
    if (!server->seat || !x12_pointer_protocols_init(server) ||
        !x12_selection_init(server))
        return false;

    x12_cursor_init(server);
    update_seat_capabilities(server);

    if (server->session) {
        server->session_input_active.notify = session_input_active;
        wl_signal_add(&server->session->events.active, &server->session_input_active);
    }
    server->pointer_focus.notify = pointer_focus;
    server->constraint_keyboard_focus.notify = keyboard_focus;
    wl_signal_add(&server->seat->keyboard_state.events.focus_change, &server->constraint_keyboard_focus);
    wl_signal_add(&server->seat->pointer_state.events.focus_change, &server->pointer_focus);
    server->new_input.notify = new_input;
    server->request_cursor.notify = request_cursor;
    wl_signal_add(&server->backend->events.new_input, &server->new_input);
    wl_signal_add(&server->seat->events.request_set_cursor, &server->request_cursor);
    return true;
}
