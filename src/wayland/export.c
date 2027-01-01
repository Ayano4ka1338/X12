#define _GNU_SOURCE
#include "export.h"
#include "layer-shell-client.h"
#include "../core/pixels.h"
#include "../input/theme.h"
#include "pointer-constraints-client.h"
#include "../server/server.h"
#include "../core/i3_ipc.h"
#include "../x11/server.h"
#include "data-control-client-protocol.h"
#include <wlr/types/wlr_seat.h>
#include "xdg-decoration-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon.h>

struct selection_channel {
    struct x12_export *bridge;
    struct wl_listener local_change;
    struct x12_selection *selection;
    struct nested_offer *incoming;
    struct zwlr_data_control_source_v1 *outgoing;
    bool importing;
};

struct x12_export {
    struct x12_x11 *x11;
    struct wl_event_source *timer;
    struct wl_event_source *socket_source, *ipc_source;
    int ipc_fd;
    struct wl_event_loop *loop;
    struct wl_event_source *repeat_timer;
    struct xkb_keymap *keymap;
    int32_t repeat_rate, repeat_delay;
    uint32_t repeat_key;
    pid_t session_pid;
    char socket_name[256];
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *shell;
    struct zwlr_layer_shell_v1 *layers;
    struct zxdg_decoration_manager_v1 *decoration_manager;
    struct wl_seat *seat;
    struct x12_server *local;
    struct selection_channel clipboard, primary;
    struct wl_list pending_offers;
    struct zwlr_data_control_manager_v1 *control;
    struct zwlr_data_control_device_v1 *device;
    char marker[64];
    struct wl_pointer *pointer;
    struct wl_surface *cursor_surface;
    uint32_t enter_serial;
    bool cursor_hidden;
    int hotspot_x, hotspot_y;
    struct zwp_pointer_constraints_v1 *constraints;
    struct zwp_confined_pointer_v1 *confinement;
    struct export_view *confined_view;
    struct wl_keyboard *keyboard;
    struct wl_list views, retired_buffers;
    bool update_scheduled;
    struct export_view *pointer_view, *keyboard_view;
    double x, y;
    uint32_t mods;
    unsigned buttons;
    struct x12_scroll scroll[2];
    struct x12_axis_frame axes[2];
};

struct export_view {
    struct wl_list link, buffers;
    struct x12_export *bridge;
    uint32_t id;
    struct wl_surface *surface;
    struct wl_callback *frame_callback;
    struct wl_event_source *draw_idle;
    struct zwlr_layer_surface_v1 *layer;
    bool layer_keyboard;
    int layer_x, layer_y;
    struct xdg_surface *xdg;
    struct xdg_toplevel *toplevel;
    struct xdg_popup *popup;
    struct export_view *popup_parent;
    int popup_x, popup_y;
    struct zxdg_toplevel_decoration_v1 *decoration;
    int width, height, requested_width, requested_height;
    struct x12_window_hints hints;
    struct export_view *transient_for;
    int pending_width, pending_height;
    char *title, *app_id;
    uint64_t generation, pending_generation;
    uint32_t configure_serial;
    bool configure_pending;
    bool configure_ack_pending;
    bool configured, seen, drawn;
};

struct export_buffer {
    struct wl_list link;
    struct wl_buffer *buffer;
    struct wl_shm_pool *pool;
    struct export_view *view;
    struct x12_pixels *page;
    void *pixels;
    size_t capacity;
    int width, height;
    bool busy;
};

static void schedule_draw(struct export_view *view);
static int update_session(struct x12_export *bridge, bool refresh);

static void destroy_buffer(struct export_buffer *item)
{
    if (item->buffer)
        wl_buffer_destroy(item->buffer);
    wl_shm_pool_destroy(item->pool);
    if (item->page)
        x12_pixels_unref(item->page);
    else
        munmap(item->pixels, item->capacity);
    wl_list_remove(&item->link);
    free(item);
}

static void buffer_release(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    struct export_buffer *item = data;
    if (item->view) {
        item->busy = false;
        schedule_draw(item->view);
    } else {
        destroy_buffer(item);
    }
}
static const struct wl_buffer_listener buffer_listener = {.release = buffer_release};

static void frame_done(void *data, struct wl_callback *callback, uint32_t time)
{
    (void)time;
    struct export_view *view = data;
    wl_callback_destroy(callback);
    view->frame_callback = NULL;
    schedule_draw(view);
}

static const struct wl_callback_listener frame_listener = {.done = frame_done};

static void queue_configure(struct export_view *view, uint32_t serial)
{
    view->configure_serial = serial;
    view->configure_pending = true;
    x12_export_schedule(view->bridge);
}

static void surface_configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
    (void)surface;
    queue_configure(data, serial);
}
static const struct xdg_surface_listener surface_listener = {.configure = surface_configure};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel, int32_t width,
                               int32_t height, struct wl_array *states)
{
    (void)toplevel; (void)states;
    struct export_view *view = data;
    view->requested_width = width;
    view->requested_height = height;
}
static void toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
    (void)toplevel;
    struct export_view *view = data;
    x12_x11_export_close(view->bridge->x11, view->id);
}
static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure, .close = toplevel_close,
};

static void popup_configure(void *data, struct xdg_popup *popup, int32_t x, int32_t y,
                            int32_t width, int32_t height)
{
    (void)popup; (void)width; (void)height;
    struct export_view *view = data;
    view->popup_x = x;
    view->popup_y = y;
}

static void popup_done(void *data, struct xdg_popup *popup)
{
    (void)popup;
    struct export_view *view = data;
    x12_x11_export_dismiss(view->bridge->x11, view->id);
}

static const struct xdg_popup_listener popup_listener = {
    .configure = popup_configure, .popup_done = popup_done,
};

static void decoration_configure(void *data, struct zxdg_toplevel_decoration_v1 *decoration,
                                 uint32_t mode)
{
    (void)data;
    (void)decoration;
    (void)mode;
    // The bridge exports X11 client contents at the configured size.
    // Decoration changes are acknowledged with the associated xdg_surface configure.
}

static const struct zxdg_toplevel_decoration_v1_listener decoration_listener = {
    .configure = decoration_configure,
};

static void ping(void *data, struct xdg_wm_base *shell, uint32_t serial)
{ (void)data; xdg_wm_base_pong(shell, serial); }
static const struct xdg_wm_base_listener shell_listener = {.ping = ping};

static void input(struct x12_export *bridge, struct export_view *view, enum x12_input_kind kind,
                  uint32_t time, uint32_t code, bool pressed)
{
    double x = bridge->x, y = bridge->y;
    // Wayland keeps motion on the press surface during the implicit grab.
    // X11 menus still need hit testing against the popup at its configured position.
    if (view && kind != X12_KEYBOARD_KEY && kind != X12_POINTER_LEAVE) {
        struct export_view *popup;
        wl_list_for_each(popup, &bridge->views, link) {
            if (popup->popup_parent != view || !popup->drawn ||
                x < popup->popup_x || y < popup->popup_y ||
                x >= popup->popup_x + popup->width || y >= popup->popup_y + popup->height)
                continue;
            x -= popup->popup_x;
            y -= popup->popup_y;
            view = popup;
            break;
        }
    }
    if (view) {
        x12_x11_export_input(bridge->x11, view->id, kind, time, code, pressed,
                            x, y, bridge->mods, bridge->buttons);
        x12_x11_flush_input(bridge->x11);
    }
}

void x12_export_move(struct x12_export *bridge, uint32_t id, uint32_t time, double x, double y)
{
    struct export_view *view = bridge->pointer_view;
    if (!view || view->id != id || view->width <= 0 || view->height <= 0) return;
    bridge->x = x < 0 ? 0 : x >= view->width ? view->width - 1 : x;
    bridge->y = y < 0 ? 0 : y >= view->height ? view->height - 1 : y;
    input(bridge, view, X12_POINTER_MOTION, time, 0, false);
}

/* Sway owns the visible pointer on the nested output. Restore a themed
 * cursor using the same enter serial even if the pointer never moved. */
static bool create_cursor(struct x12_export *bridge)
{
    struct x12_theme *theme = bridge->local->cursor.theme;
    const struct x12_shape *shape = x12_theme_lookup(theme, "default");
    if (!shape) shape = x12_theme_lookup(theme, "left_ptr");
    if (!shape) shape = x12_theme_builtin(theme, "default");
    if (!shape || !shape->count) return false;
    const struct x12_cursor_frame *frame = &shape->frames[0];
    int width = frame->image->buffer.width, height = frame->image->buffer.height;
    size_t bytes = (size_t)width * height * 4;
    int fd = memfd_create("x12-cursor", MFD_CLOEXEC);
    if (fd < 0) return false;
    struct wl_shm_pool *pool = NULL;
    if (write(fd, frame->image->data, bytes) == (ssize_t)bytes)
        pool = wl_shm_create_pool(bridge->shm, fd, bytes);
    close(fd);
    if (!pool) return false;
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, width, height,
                                                         width * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!buffer) return false;
    bridge->cursor_surface = wl_compositor_create_surface(bridge->compositor);
    if (bridge->cursor_surface) {
        bridge->hotspot_x = frame->x;
        bridge->hotspot_y = frame->y;
        wl_surface_attach(bridge->cursor_surface, buffer, 0, 0);
        wl_surface_damage(bridge->cursor_surface, 0, 0, width, height);
        wl_surface_commit(bridge->cursor_surface);
    }
    wl_buffer_destroy(buffer);
    return bridge->cursor_surface != NULL;
}

static void sync_cursor(struct x12_export *bridge, bool entered)
{
    if (!bridge->pointer || !bridge->pointer_view) return;
    bool hidden = x12_x11_export_captured(bridge->x11);
    if (!entered && bridge->cursor_hidden == hidden) return;
    if (!bridge->cursor_surface && !create_cursor(bridge)) return;
    wl_pointer_set_cursor(bridge->pointer, bridge->enter_serial,
        hidden ? NULL : bridge->cursor_surface, bridge->hotspot_x, bridge->hotspot_y);
    bridge->cursor_hidden = hidden;
}

/* A queued seat event can outlive a destroyed surface. libwayland
 * then passes NULL. Never clear a newer focus for a stale leave. */
static void pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y)
{
    (void)pointer;
    struct x12_export *bridge = data;
    if (!surface) return;
    memset(bridge->scroll, 0, sizeof(bridge->scroll));
    memset(bridge->axes, 0, sizeof(bridge->axes));
    bridge->pointer_view = wl_surface_get_user_data(surface);
    bridge->enter_serial = serial;
    bridge->x = wl_fixed_to_double(x); bridge->y = wl_fixed_to_double(y);
    input(bridge, bridge->pointer_view, X12_POINTER_ENTER, 0, 0, false);
    sync_cursor(bridge, true);
}
static void pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial, struct wl_surface *surface)
{
    (void)pointer; (void)serial;
    struct x12_export *bridge = data;
    if (!bridge->pointer_view || bridge->pointer_view->surface != surface) return;
    input(bridge, bridge->pointer_view, X12_POINTER_LEAVE, 0, 0, false);
    bridge->pointer_view = NULL;
    bridge->buttons = 0;
}
static void pointer_motion(void *data, struct wl_pointer *pointer, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)pointer;
    struct x12_export *bridge = data;
    bridge->x = wl_fixed_to_double(x); bridge->y = wl_fixed_to_double(y);
    input(bridge, bridge->pointer_view, X12_POINTER_MOTION, time, 0, false);
}
static void pointer_button(void *data, struct wl_pointer *pointer, uint32_t serial, uint32_t time,
                           uint32_t button, uint32_t state)
{
    (void)pointer; (void)serial;
    struct x12_export *bridge = data;
    bool pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (button >= BTN_LEFT && button <= BTN_TASK) {
        unsigned bit = 1u << (button - BTN_LEFT);
        if (pressed) bridge->buttons |= bit; else bridge->buttons &= ~bit;
    }
    input(bridge, bridge->pointer_view, X12_POINTER_BUTTON, time, button, pressed);
}
static void pointer_frame(void *data, struct wl_pointer *pointer)
{
    (void)pointer;
    struct x12_export *bridge = data;
    for (unsigned axis = 0; axis < 2; axis++) {
        struct x12_axis_frame *a = &bridge->axes[axis];
        if (a->active) {
            int clicks = x12_scroll_clicks(&bridge->scroll[axis], a->delta, a->units);
            uint32_t button = 4 + 2 * axis + (clicks > 0);
            for (int i = 0; i < abs(clicks); ++i) {
                input(bridge, bridge->pointer_view, X12_POINTER_SCROLL, a->time, button, true);
                input(bridge, bridge->pointer_view, X12_POINTER_SCROLL, a->time, button, false);
            }
        }
        if (a->stopped) bridge->scroll[axis] = (struct x12_scroll){0};
        *a = (struct x12_axis_frame){0};
    }
}

static void pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    struct x12_export *bridge = data;
    if (axis > 1 || !value) return;
    struct x12_axis_frame *a = &bridge->axes[axis];
    a->active = true;
    a->time = time;
    a->delta += wl_fixed_to_double(value);
    if (wl_pointer_get_version(pointer) < WL_POINTER_FRAME_SINCE_VERSION) {
        /* Old compositors supply no separate wheel metadata. */
        a->units = value < 0 ? -120 : 120;
        pointer_frame(data, pointer);
    }
}

static void pointer_units(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t units)
{
    (void)pointer;
    struct x12_export *bridge = data;
    if (axis <= 1) x12_axis_units(&bridge->axes[axis], units);
}

static void pointer_discrete(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t steps)
{
    (void)pointer;
    struct x12_export *bridge = data;
    if (axis <= 1) x12_axis_units(&bridge->axes[axis], (int64_t)steps * 120);
}

static void pointer_stop(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis)
{
    (void)pointer; (void)time;
    struct x12_export *bridge = data;
    if (axis <= 1) bridge->axes[axis].stopped = true;
}

static void pointer_source(void *data, struct wl_pointer *pointer, uint32_t source)
{
    (void)data; (void)pointer; (void)source;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter, .leave = pointer_leave, .motion = pointer_motion,
    .button = pointer_button, .axis = pointer_axis, .frame = pointer_frame,
    .axis_value120 = pointer_units, .axis_discrete = pointer_discrete,
    .axis_stop = pointer_stop, .axis_source = pointer_source,
};
static void keyboard_keymap(void *data, struct wl_keyboard *keyboard, uint32_t format, int32_t fd, uint32_t size)
{
    (void)keyboard;
    struct x12_export *bridge = data;
    wl_event_source_timer_update(bridge->repeat_timer, 0);
    xkb_keymap_unref(bridge->keymap);
    bridge->keymap = NULL;
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 1) {
        const char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map != MAP_FAILED) {
            struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
            if (context) {
                bridge->keymap = xkb_keymap_new_from_buffer(context, map, size - 1,
                    XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
                xkb_context_unref(context);
            }
            munmap((void *)map, size);
        }
    }
    close(fd);
}

static int repeat_export_key(void *data)
{
    struct x12_export *bridge = data;
    if (!bridge->keyboard_view || bridge->repeat_rate <= 0)
        return 0;
    input(bridge, bridge->keyboard_view, X12_KEYBOARD_KEY, 0, bridge->repeat_key, false);
    input(bridge, bridge->keyboard_view, X12_KEYBOARD_KEY, 0, bridge->repeat_key, true);
    int interval = 1000 / bridge->repeat_rate;
    wl_event_source_timer_update(bridge->repeat_timer, interval > 0 ? interval : 1);
    return 0;
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *keyboard, int32_t rate, int32_t delay)
{
    (void)keyboard;
    struct x12_export *bridge = data;
    bridge->repeat_rate = rate;
    bridge->repeat_delay = delay;
    if (rate <= 0)
        wl_event_source_timer_update(bridge->repeat_timer, 0);
}
static void keyboard_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface, struct wl_array *keys)
{
    (void)keyboard; (void)serial; (void)keys;
    struct x12_export *bridge = data;
    if (!surface) return;
    wl_event_source_timer_update(bridge->repeat_timer, 0);
    bridge->keyboard_view = wl_surface_get_user_data(surface);
    if (bridge->keyboard_view) x12_x11_export_focus(bridge->x11, bridge->keyboard_view->id);
}
static void keyboard_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface)
{
    (void)keyboard; (void)serial;
    struct x12_export *bridge = data;
    if (!bridge->keyboard_view || bridge->keyboard_view->surface != surface) return;
    wl_event_source_timer_update(bridge->repeat_timer, 0);
    bridge->keyboard_view = NULL;
    x12_x11_export_focus(bridge->x11, 0);
}
static void keyboard_key(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time, uint32_t key, uint32_t state)
{
    (void)keyboard; (void)serial;
    struct x12_export *bridge = data;
    bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;
    input(bridge, bridge->keyboard_view, X12_KEYBOARD_KEY, time, key, pressed);
    if (!pressed && key == bridge->repeat_key)
        wl_event_source_timer_update(bridge->repeat_timer, 0);
    if (pressed && bridge->keyboard_view && bridge->repeat_rate > 0 &&
            bridge->keymap && key <= 247 && xkb_keymap_key_repeats(bridge->keymap, key + 8)) {
        bridge->repeat_key = key;
        wl_event_source_timer_update(bridge->repeat_timer,
            bridge->repeat_delay > 0 ? bridge->repeat_delay : 1);
    }
}
static void keyboard_mods(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t depressed,
                          uint32_t latched, uint32_t locked, uint32_t group)
{
    (void)keyboard; (void)serial; (void)group;
    struct x12_export *bridge = data;
    bridge->mods = depressed | latched | locked;
}
static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap, .enter = keyboard_enter, .leave = keyboard_leave,
    .key = keyboard_key, .modifiers = keyboard_mods, .repeat_info = keyboard_repeat_info,
};
bool x12_export_can_confine(const struct x12_export *bridge)
{
    return bridge && bridge->constraints && bridge->pointer;
}

/* The compositor activates a persistent constraint on focus and suspends
 * it on leave. Neither transition ends the X11 grab. */
static void confinement_changed(void *data, struct zwp_confined_pointer_v1 *constraint)
{
    (void)data; (void)constraint;
}

void x12_export_confine(struct x12_export *bridge, uint32_t id)
{
    if (bridge->confined_view && bridge->confined_view->id == id) return;
    if (bridge->confinement) {
        zwp_confined_pointer_v1_destroy(bridge->confinement);
        bridge->confinement = NULL;
        bridge->confined_view = NULL;
    }
    if (!id || !x12_export_can_confine(bridge)) return;
    struct export_view *view;
    wl_list_for_each(view, &bridge->views, link) {
        if (view->id != id) continue;
        static const struct zwp_confined_pointer_v1_listener listener = {
            .confined = confinement_changed, .unconfined = confinement_changed,
        };
        bridge->confinement = zwp_pointer_constraints_v1_confine_pointer(
            bridge->constraints, view->surface, bridge->pointer, NULL,
            ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
        if (bridge->confinement) {
            bridge->confined_view = view;
            zwp_confined_pointer_v1_add_listener(bridge->confinement, &listener, bridge);
        }
        break;
    }
}

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
    struct x12_export *bridge = data;
    if (!(caps & WL_SEAT_CAPABILITY_POINTER) && bridge->pointer) {
        x12_export_confine(bridge, 0);
        input(bridge, bridge->pointer_view, X12_POINTER_LEAVE, 0, 0, false);
        bridge->pointer_view = NULL;
        bridge->buttons = 0;
        if (wl_pointer_get_version(bridge->pointer) >= WL_POINTER_RELEASE_SINCE_VERSION)
            wl_pointer_release(bridge->pointer);
        else
            wl_pointer_destroy(bridge->pointer);
        bridge->pointer = NULL;
    }
    if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && bridge->keyboard) {
        bridge->keyboard_view = NULL;
        x12_x11_export_focus(bridge->x11, 0);
        x12_export_reset_input(bridge);
        if (wl_keyboard_get_version(bridge->keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
            wl_keyboard_release(bridge->keyboard);
        else
            wl_keyboard_destroy(bridge->keyboard);
        bridge->keyboard = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !bridge->pointer) {
        bridge->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(bridge->pointer, &pointer_listener, bridge);
        x12_export_schedule(bridge);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !bridge->keyboard) {
        bridge->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(bridge->keyboard, &keyboard_listener, bridge);
    }
}
static void seat_name(void *data, struct wl_seat *seat, const char *name)
{ (void)data; (void)seat; (void)name; }
static const struct wl_seat_listener seat_listener = {.capabilities = seat_caps, .name = seat_name};
#include "clipboard.inc"

static void registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
    struct x12_export *bridge = data;
    if (!strcmp(interface, "wl_compositor")) bridge->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
    else if (!strcmp(interface, "wl_shm")) bridge->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    else if (!strcmp(interface, "xdg_wm_base")) {
        bridge->shell = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(bridge->shell, &shell_listener, bridge);
    } else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name) && !bridge->layers) {
        bridge->layers = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface,
                                          version < 4 ? version : 4);
    } else if (!strcmp(interface, zxdg_decoration_manager_v1_interface.name) &&
               !bridge->decoration_manager) {
        bridge->decoration_manager = wl_registry_bind(registry, name,
            &zxdg_decoration_manager_v1_interface, 1);
    } else if (!strcmp(interface, "zwp_pointer_constraints_v1") && !bridge->constraints) {
        bridge->constraints = wl_registry_bind(registry, name, &zwp_pointer_constraints_v1_interface, 1);
    } else if (!strcmp(interface, "wl_seat") && !bridge->seat) {
        bridge->seat = wl_registry_bind(registry, name, &wl_seat_interface, version < 8 ? version : 8);
        wl_seat_add_listener(bridge->seat, &seat_listener, bridge);
    } else if (!strcmp(interface, zwlr_data_control_manager_v1_interface.name) && !bridge->control) {
        bridge->control = wl_registry_bind(registry, name, &zwlr_data_control_manager_v1_interface,
                                           version < 2 ? version : 2);
    }
    nested_clipboard_init(bridge);
}
static void registry_remove(void *data, struct wl_registry *registry, uint32_t name)
{ (void)data; (void)registry; (void)name; }
static const struct wl_registry_listener registry_listener = {.global = registry_global, .global_remove = registry_remove};

static void view_destroy(struct export_view *view)
{
    struct x12_export *bridge = view->bridge;
    if (bridge->confined_view == view) x12_export_confine(bridge, 0);
    struct export_view *child;
    wl_list_for_each(child, &bridge->views, link)
        if (child->transient_for == view) child->transient_for = NULL;
    if (bridge->pointer_view == view) bridge->pointer_view = NULL;
    if (bridge->keyboard_view == view) {
        bridge->keyboard_view = NULL;
        wl_event_source_timer_update(bridge->repeat_timer, 0);
        x12_x11_export_focus(bridge->x11, 0);
    }
    struct export_buffer *buffer, *next;
    wl_list_for_each_safe(buffer, next, &view->buffers, link) {
        if (buffer->busy) {
            buffer->view = NULL;
            wl_list_remove(&buffer->link);
            wl_list_insert(&bridge->retired_buffers, &buffer->link);
        } else {
            destroy_buffer(buffer);
        }
    }
    if (view->draw_idle)
        wl_event_source_remove(view->draw_idle);
    if (view->decoration)
        zxdg_toplevel_decoration_v1_destroy(view->decoration);
    if (view->frame_callback)
        wl_callback_destroy(view->frame_callback);
    if (view->popup)
        xdg_popup_destroy(view->popup);
    if (view->toplevel)
        xdg_toplevel_destroy(view->toplevel);
    if (view->xdg) xdg_surface_destroy(view->xdg);
    if (view->layer) zwlr_layer_surface_v1_destroy(view->layer);
    wl_surface_destroy(view->surface);
    wl_list_remove(&view->link); free(view->title); free(view->app_id); free(view);
}

static struct export_buffer *acquire_buffer(struct export_view *view, int width, int height,
                                           bool resize, bool upload)
{
    struct x12_export *bridge = view->bridge;
    size_t size = (size_t)width * height * 4;
    unsigned busy = 0, retained = 0;
    struct export_buffer *buffer, *next;
    wl_list_for_each_safe(buffer, next, &view->buffers, link) {
        if (buffer->busy) {
            ++busy;
            continue;
        }
        if (buffer->page && !x12_pixels_writable(buffer->page)) {
            ++retained;
            continue;
        }
        if ((!upload && buffer->capacity >= size) ||
            (buffer->page && buffer->page->buffer.width == width && buffer->page->buffer.height == height))
            goto configure;
        destroy_buffer(buffer);
    }
    // Sway may retain the old frame for its resize transaction while another
    // buffer is still in use. Reserve one slot for the transaction's new size.
    if (busy >= (resize ? 3u : 2u) || (upload && busy + retained >= 3))
        return NULL;

    /* Keep spare capacity for interactive resize. Direct uploads need
     * an exact drawable geometry for X11 readback and partial updates. */
    size_t capacity = upload ? size : 4096;
    while (capacity < size)
        capacity *= 2;
    int fd = memfd_create("x12-export", MFD_CLOEXEC);
    if (fd < 0)
        return NULL;
    if (ftruncate(fd, capacity) < 0) {
        close(fd);
        return NULL;
    }
    buffer = calloc(1, sizeof(*buffer));
    if (!buffer) {
        close(fd);
        return NULL;
    }
    buffer->capacity = capacity;
    if (upload) {
        buffer->page = x12_pixels_map(width, height, fd);
        buffer->pixels = buffer->page ? buffer->page->data : MAP_FAILED;
    } else {
        buffer->pixels = mmap(NULL, capacity, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    if (buffer->pixels == MAP_FAILED) {
        close(fd);
        free(buffer);
        return NULL;
    }
    buffer->pool = wl_shm_create_pool(bridge->shm, fd, capacity);
    close(fd);
    if (!buffer->pool) {
        if (buffer->page) x12_pixels_unref(buffer->page);
        else munmap(buffer->pixels, capacity);
        free(buffer);
        return NULL;
    }
    buffer->view = view;
    wl_list_insert(&view->buffers, &buffer->link);

configure:
    if (buffer->buffer && (buffer->width != width || buffer->height != height)) {
        wl_buffer_destroy(buffer->buffer);
        buffer->buffer = NULL;
    }
    if (!buffer->buffer) {
        buffer->buffer = wl_shm_pool_create_buffer(buffer->pool, 0, width, height,
                                                   width * 4, WL_SHM_FORMAT_XRGB8888);
        if (!buffer->buffer)
            return NULL;
        wl_buffer_add_listener(buffer->buffer, &buffer_listener, buffer);
        buffer->width = width;
        buffer->height = height;
    }
    return buffer;
}

/* The socket writer, X11 drawable and compositor must never write the
 * same page concurrently. The pool keeps one owner, X11 retains another
 * until replacement, and wl_buffer.release clears the reader's busy flag. */
struct x12_pixels *x12_export_acquire_page(struct x12_export *bridge, uint32_t id, int width, int height)
{
    if (!x12_export_ready(bridge) || (uint64_t)width * height > 8u * 1024 * 1024)
        return NULL;
    struct export_view *view;
    wl_list_for_each(view, &bridge->views, link) {
        if (view->id != id) continue;
        if (!view->drawn || view->width != width || view->height != height)
            return NULL;
        struct export_buffer *buffer = acquire_buffer(view, width, height, false, true);
        return buffer ? x12_pixels_ref(buffer->page) : NULL;
    }
    return NULL;
}

static void ack_configure(struct export_view *view)
{
    view->configure_ack_pending = false;
    if (view->layer)
        zwlr_layer_surface_v1_ack_configure(view->layer, view->configure_serial);
    else
        xdg_surface_ack_configure(view->xdg, view->configure_serial);
}

static void draw_view(void *data)
{
    struct export_view *view = data;
    view->draw_idle = NULL;
    struct x12_export *bridge = view->bridge;
    if (!x12_export_ready(bridge) || view->configure_pending)
        return;
    int width = view->pending_width, height = view->pending_height;
    uint64_t generation = view->pending_generation;
    bool same_size = view->drawn && view->width == width && view->height == height;
    bool unchanged = same_size && view->generation == generation;
    if (unchanged) {
        if (view->configure_ack_pending) {
            ack_configure(view);
            wl_surface_commit(view->surface);
            update_session(bridge, false);
        }
        return;
    }
    // A new size must satisfy the compositor's resize transaction even if
    // the previous frame callback has not arrived yet.
    if (view->frame_callback && same_size)
        return;
    if (width <= 0 || height <= 0 || (uint64_t)width * height > 8u * 1024 * 1024) return;
    const struct x12_pixels *page = x12_x11_export_page(bridge->x11, view->id, width, height);
    struct export_buffer *buffer = NULL, *candidate;
    if (page) {
        wl_list_for_each(candidate, &view->buffers, link) {
            if (candidate->page == page && !candidate->busy) {
                buffer = candidate;
                break;
            }
        }
    }
    if (!buffer) {
        buffer = acquire_buffer(view, width, height,
            view->drawn && view->configure_ack_pending && !same_size, false);
        if (!buffer || !x12_x11_export_draw(bridge->x11, view->id, buffer->pixels, width, height))
            return;
    }
    buffer->busy = true;
    if (view->configure_ack_pending)
        ack_configure(view);
    if (!view->frame_callback) {
        view->frame_callback = wl_surface_frame(view->surface);
        if (view->frame_callback)
            wl_callback_add_listener(view->frame_callback, &frame_listener, view);
    }
    wl_surface_attach(view->surface, buffer->buffer, 0, 0);
    wl_surface_damage(view->surface, 0, 0, width, height);
    wl_surface_commit(view->surface);
    if (!view->drawn && view->toplevel)
        x12_export_schedule(bridge);
    view->drawn = true;
    view->generation = generation;
    view->width = width;
    view->height = height;
    update_session(bridge, false);
}

static void schedule_draw(struct export_view *view)
{
    if (!view->configured || view->configure_pending || view->draw_idle)
        return;
    bool same_size = view->drawn && view->width == view->pending_width &&
        view->height == view->pending_height;
    if (same_size && !view->configure_ack_pending &&
            (view->generation == view->pending_generation || view->frame_callback))
        return;
    view->draw_idle = wl_event_loop_add_idle(view->bridge->loop, draw_view, view);
}

/* A complete image on a configured surface needs neither a window-list
 * refresh nor its batching timer. Keep the existing frame callback gate. */
bool x12_export_frame(struct x12_export *bridge, uint32_t id, int width, int height, uint64_t generation)
{
    if (!x12_export_ready(bridge)) return false;
    struct export_view *view;
    wl_list_for_each(view, &bridge->views, link) {
        if (view->id != id) continue;
        if (!view->drawn || view->configure_pending ||
            view->pending_width != width || view->pending_height != height)
            return false;
        view->pending_generation = generation;
        schedule_draw(view);
        return true;
    }
    return false;
}

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *layer,
                            uint32_t serial, uint32_t width, uint32_t height)
{
    (void)layer; (void)width; (void)height;
    queue_configure(data, serial);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *layer)
{
    (void)layer;
    struct export_view *view = data;
    x12_x11_export_dismiss(view->bridge->x11, view->id);
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = layer_configure, .closed = layer_closed,
};

static struct export_view *find_view(struct x12_export *bridge, uint32_t id)
{
    struct export_view *view;
    wl_list_for_each(view, &bridge->views, link)
        if (view->id == id) return view;
    return NULL;
}

static struct export_view *create_view(struct x12_export *bridge, uint32_t id)
{
    struct export_view *view = calloc(1, sizeof(*view));
    if (!view) return NULL;
    view->bridge = bridge;
    view->id = id;
    wl_list_init(&view->buffers);
    view->surface = wl_compositor_create_surface(bridge->compositor);
    if (!view->surface) {
        free(view);
        return NULL;
    }
    wl_surface_set_user_data(view->surface, view);
    wl_list_insert(&bridge->views, &view->link);
    return view;
}

/* A standalone override-redirect window has root coordinates and no
 * xdg_popup parent. Only the owner of an X keyboard grab requests focus. */
void x12_export_overlay(struct x12_export *bridge, uint32_t id, int width, int height,
                        uint64_t generation, int x, int y, bool keyboard)
{
    if (!bridge->layers) return;
    struct export_view *view = find_view(bridge, id);
    if (view && !view->layer) {
        view_destroy(view);
        view = NULL;
    }
    if (!view) {
        view = create_view(bridge, id);
        if (!view) return;
        view->layer = zwlr_layer_shell_v1_get_layer_surface(bridge->layers, view->surface,
            NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "x12-override-redirect");
        if (!view->layer) { view_destroy(view); return; }
        zwlr_layer_surface_v1_add_listener(view->layer, &layer_listener, view);
        zwlr_layer_surface_v1_set_anchor(view->layer,
            ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
        zwlr_layer_surface_v1_set_exclusive_zone(view->layer, -1);
    }
    if (view->pending_width != width || view->pending_height != height ||
        view->layer_x != x || view->layer_y != y || view->layer_keyboard != keyboard) {
        view->layer_x = x;
        view->layer_y = y;
        view->layer_keyboard = keyboard;
        zwlr_layer_surface_v1_set_size(view->layer, width, height);
        zwlr_layer_surface_v1_set_margin(view->layer, y, 0, 0, x);
        zwlr_layer_surface_v1_set_keyboard_interactivity(view->layer, keyboard ?
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE :
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        wl_surface_commit(view->surface);
    }
    view->seen = true;
    view->pending_width = width;
    view->pending_height = height;
    view->pending_generation = generation;
    schedule_draw(view);
}

void x12_export_window(struct x12_export *bridge, uint32_t id, int width, int height,
                       const char *title, const char *app_id, uint64_t generation,
                       uint32_t parent_id, int x, int y)
{
    struct export_view *view = find_view(bridge, id);
    struct export_view *parent = parent_id ? find_view(bridge, parent_id) : NULL;
    if (parent_id && (!parent || !parent->xdg || !parent->drawn || !parent->seen))
        return;
    if (view && (view->layer || view->popup_parent != parent)) {
        view_destroy(view);
        view = NULL;
    }
    if (!view) {
        view = create_view(bridge, id);
        if (!view) return;
        view->xdg = xdg_wm_base_get_xdg_surface(bridge->shell, view->surface);
        xdg_surface_add_listener(view->xdg, &surface_listener, view);
        if (parent) {
            view->popup_parent = parent;
            struct xdg_positioner *positioner = xdg_wm_base_create_positioner(bridge->shell);
            xdg_positioner_set_size(positioner, width, height);
            xdg_positioner_set_anchor_rect(positioner, 0, 0, 1, 1);
            xdg_positioner_set_anchor(positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
            xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
            xdg_positioner_set_offset(positioner, x, y);
            xdg_positioner_set_constraint_adjustment(positioner,
                XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
                XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
            view->popup = xdg_surface_get_popup(view->xdg, parent->xdg, positioner);
            xdg_positioner_destroy(positioner);
            xdg_popup_add_listener(view->popup, &popup_listener, view);
        } else {
            view->toplevel = xdg_surface_get_toplevel(view->xdg);
            xdg_toplevel_add_listener(view->toplevel, &toplevel_listener, view);
            if (bridge->decoration_manager) {
                view->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
                    bridge->decoration_manager, view->toplevel);
                if (view->decoration) {
                    zxdg_toplevel_decoration_v1_add_listener(view->decoration,
                        &decoration_listener, view);
                }
            }
        }
    }
    bool commit = !view->pending_width;
    view->seen = true;
    if (view->toplevel) {
        struct x12_window_hints hints = x12_x11_export_hints(bridge->x11, id);
        struct export_view *owner = hints.parent ? find_view(bridge, hints.parent) : NULL;
        if (owner && !owner->toplevel) owner = NULL;
        for (struct export_view *v = owner; v; v = v->transient_for)
            if (v == view) { owner = NULL; break; }
        if (view->transient_for != owner) {
            xdg_toplevel_set_parent(view->toplevel, owner ? owner->toplevel : NULL);
            view->transient_for = owner;
            commit = true;
        }
        if (view->decoration && (!view->pending_width || hints.undecorated != view->hints.undecorated)) {
            zxdg_toplevel_decoration_v1_set_mode(view->decoration, hints.undecorated ?
                ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
            commit = true;
        }
        /* Establish the normal layout before entering fullscreen so
         * Sway can restore the same floating window on exit. */
        if (!view->drawn && hints.floating) hints.fullscreen = false;
        if (hints.fullscreen != view->hints.fullscreen) {
            if (hints.fullscreen) xdg_toplevel_set_fullscreen(view->toplevel, NULL);
            else xdg_toplevel_unset_fullscreen(view->toplevel);
            commit = true;
        }
        /* Preserve the application's initial geometry through mapping.
         * Subsequent resizes use its actual ICCCM size limits. */
        if (!view->drawn && hints.floating) {
            hints.min_width = hints.max_width = width;
            hints.min_height = hints.max_height = height;
        }
        if (view->hints.min_width != hints.min_width || view->hints.min_height != hints.min_height ||
            view->hints.max_width != hints.max_width || view->hints.max_height != hints.max_height) {
            xdg_toplevel_set_min_size(view->toplevel, hints.min_width, hints.min_height);
            xdg_toplevel_set_max_size(view->toplevel, hints.max_width, hints.max_height);
            commit = true;
        }
        view->hints = hints;
    }
    if (view->toplevel && (!view->title || strcmp(view->title, title))) { free(view->title); view->title = strdup(title); xdg_toplevel_set_title(view->toplevel, title); }
    if (view->toplevel && (!view->app_id || strcmp(view->app_id, app_id))) { free(view->app_id); view->app_id = strdup(app_id); xdg_toplevel_set_app_id(view->toplevel, app_id); }
    if (commit) wl_surface_commit(view->surface);
    view->pending_width = width;
    view->pending_height = height;
    view->pending_generation = generation;
    schedule_draw(view);
}

/* Sway drops unread commands if it sees a hangup first. Keep the socket
 * open until the reply is ready without blocking the input loop. */
static int finish_ipc(int fd, uint32_t mask, void *data)
{
    (void)mask;
    struct x12_export *bridge = data;
    wl_event_source_remove(bridge->ipc_source);
    bridge->ipc_source = NULL;
    close(fd);
    return 0;
}

/* A tray menu without a parent is sent by Qt as an unconstrained
 * xdg_toplevel directly to Sway. Keep its natural size at the pointer.
 * Match the menu title as well as the app ID to leave dialogs alone. */
static void sway_tray_menu(struct x12_export *bridge, const char *runtime, pid_t pid)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    int n = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/sway-ipc.%u.%d.sock",
                     runtime, (unsigned)getuid(), (int)pid);
    if (n < 0 || (size_t)n >= sizeof(addr.sun_path)) return;
    int fd = x12_i3_command(&addr, pid,
        "for_window [app_id=\"^nm-tray$\" title=\"^nm-tray$\"] floating enable; "
        "for_window [app_id=\"^nm-tray$\" title=\"^nm-tray$\"] border none; "
        "for_window [app_id=\"^nm-tray$\" title=\"^nm-tray$\"] move position cursor");
    if (fd < 0) return;
    bridge->ipc_fd = fd;
    bridge->ipc_source = wl_event_loop_add_fd(bridge->loop, fd, WL_EVENT_READABLE, finish_ipc, bridge);
    if (!bridge->ipc_source) close(fd);
}

/* Only connect to a Wayland compositor in the process group started by X12.
 * A host compositor may have an identically numbered socket in the runtime directory. */
static bool connect_session(struct x12_export *bridge)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime) return false;
    DIR *directory = opendir(runtime);
    if (!directory) return false;
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        if (strncmp(entry->d_name, "wayland-", 8) || strstr(entry->d_name, ".lock"))
            continue;
        struct stat status;
        if (fstatat(dirfd(directory), entry->d_name, &status, AT_SYMLINK_NOFOLLOW) < 0 ||
            !S_ISSOCK(status.st_mode) || status.st_uid != getuid())
            continue;
        struct wl_display *display = wl_display_connect(entry->d_name);
        if (!display) continue;
        struct ucred peer;
        socklen_t length = sizeof(peer);
        if (getsockopt(wl_display_get_fd(display), SOL_SOCKET, SO_PEERCRED, &peer, &length) < 0 ||
            peer.uid != getuid() || getpgid(peer.pid) != bridge->session_pid) {
            wl_display_disconnect(display);
            continue;
        }
        sway_tray_menu(bridge, runtime, peer.pid);
        bridge->display = display;
        snprintf(bridge->socket_name, sizeof(bridge->socket_name), "%s", entry->d_name);
        bridge->registry = wl_display_get_registry(display);
        wl_registry_add_listener(bridge->registry, &registry_listener, bridge);
        printf("WAYLAND_DISPLAY=%s\n", entry->d_name);
        fflush(stdout);
        closedir(directory);
        return true;
    }
    closedir(directory);
    return false;
}

static int socket_ready(int fd, uint32_t mask, void *data);

static int disconnect_session(struct x12_export *bridge)
{
    wl_event_source_timer_update(bridge->timer, 0);
    bridge->update_scheduled = false;
    if (bridge->socket_source) {
        wl_event_source_remove(bridge->socket_source);
        bridge->socket_source = NULL;
    }
    wl_event_source_timer_update(bridge->repeat_timer, 0);
    bridge->socket_name[0] = 0;
    nested_finished(bridge, bridge->device);
    x12_x11_export_restore(bridge->x11);
    return 0;
}

static int update_session(struct x12_export *bridge, bool refresh)
{
    if (refresh && x12_export_ready(bridge)) {
        struct export_view *view, *next;
        wl_list_for_each(view, &bridge->views, link) {
            view->seen = false;
            if (!view->configure_pending)
                continue;
            bool resize = view->toplevel && view->requested_width > 0 &&
                view->requested_height > 0 && (view->requested_width != view->width ||
                view->requested_height != view->height);
            view->configure_pending = false;
            view->configure_ack_pending = true;
            view->configured = true;
            if (resize) {
                x12_x11_export_resize(bridge->x11, view->id,
                    view->requested_width, view->requested_height);
            }
        }
        x12_x11_export_refresh(bridge->x11, bridge);
        sync_cursor(bridge, false);
        wl_list_for_each_safe(view, next, &bridge->views, link) {
            if (!view->seen)
                view_destroy(view);
        }
    }
    uint32_t mask = WL_EVENT_READABLE;
    if (wl_display_flush(bridge->display) < 0) {
        if (errno != EAGAIN)
            return disconnect_session(bridge);
        mask |= WL_EVENT_WRITABLE;
    }
    if (wl_event_source_fd_update(bridge->socket_source, mask) < 0)
        return disconnect_session(bridge);
    return 0;
}

static int tick(void *data)
{
    struct x12_export *bridge = data;
    bridge->update_scheduled = false;
    if (!bridge->display) {
        if (!connect_session(bridge)) {
            wl_event_source_timer_update(bridge->timer, 100);
            return 0;
        }
        bridge->socket_source = wl_event_loop_add_fd(bridge->loop,
            wl_display_get_fd(bridge->display), WL_EVENT_READABLE, socket_ready, bridge);
        if (!bridge->socket_source)
            return disconnect_session(bridge);
    }
    return update_session(bridge, true);
}

static int socket_ready(int fd, uint32_t mask, void *data)
{
    (void)fd;
    struct x12_export *bridge = data;
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))
        return disconnect_session(bridge);
    if (!(mask & WL_EVENT_READABLE))
        return update_session(bridge, false);

    bool was_ready = x12_export_ready(bridge);
    while (wl_display_prepare_read(bridge->display) != 0) {
        if (wl_display_dispatch_pending(bridge->display) < 0)
            return disconnect_session(bridge);
    }
    if (wl_display_read_events(bridge->display) < 0 ||
            wl_display_dispatch_pending(bridge->display) < 0)
        return disconnect_session(bridge);
    return update_session(bridge, !was_ready);
}

void x12_export_reset_input(struct x12_export *bridge)
{
    if (!bridge)
        return;
    bridge->buttons = 0;
    bridge->mods = 0;
    wl_event_source_timer_update(bridge->repeat_timer, 0);
}

void x12_export_schedule(struct x12_export *bridge)
{
    /* Clipboard traffic can be ready before the window globals. The
     * refresh path checks those separately before exporting any views. */
    if (bridge && bridge->socket_source && !bridge->update_scheduled)
        bridge->update_scheduled = wl_event_source_timer_update(bridge->timer, 1) == 0;
}

struct x12_export *x12_export_create(struct x12_x11 *x11, struct wl_event_loop *loop, struct x12_server *local, pid_t session_pid)
{
    if (session_pid <= 0) return NULL;
    struct x12_export *bridge = calloc(1, sizeof(*bridge)); if (!bridge) return NULL;
    bridge->local = local;
    wl_list_init(&bridge->pending_offers);
    bridge->x11 = x11; bridge->session_pid = session_pid;
    bridge->loop = loop;
    wl_list_init(&bridge->views); wl_list_init(&bridge->retired_buffers);
    bridge->timer = wl_event_loop_add_timer(loop, tick, bridge);
    bridge->repeat_timer = wl_event_loop_add_timer(loop, repeat_export_key, bridge);
    if (!bridge->timer || !bridge->repeat_timer) { x12_export_destroy(bridge); return NULL; }
    wl_event_source_timer_update(bridge->timer, 1);
    return bridge;
}
const char *x12_export_display(const struct x12_export *bridge)
{
    return bridge && bridge->socket_name[0] ? bridge->socket_name : NULL;
}

bool x12_export_ready(const struct x12_export *bridge)
{
    return x12_export_display(bridge) && bridge->compositor && bridge->shm && bridge->shell;
}

void x12_export_destroy(struct x12_export *bridge)
{
    if (!bridge) return;
    if (bridge->ipc_source) finish_ipc(bridge->ipc_fd, 0, bridge);
    if (bridge->timer) wl_event_source_remove(bridge->timer);
    if (bridge->socket_source) wl_event_source_remove(bridge->socket_source);
    bridge->socket_source = NULL;
    xkb_keymap_unref(bridge->keymap);
    struct export_view *view, *next;
    wl_list_for_each_safe(view, next, &bridge->views, link) view_destroy(view);
    if (bridge->repeat_timer) wl_event_source_remove(bridge->repeat_timer);
    struct export_buffer *buffer, *next_buffer;
    wl_list_for_each_safe(buffer, next_buffer, &bridge->retired_buffers, link) destroy_buffer(buffer);
    if (bridge->keyboard) wl_keyboard_destroy(bridge->keyboard);
    if (bridge->constraints) zwp_pointer_constraints_v1_destroy(bridge->constraints);
    if (bridge->cursor_surface) wl_surface_destroy(bridge->cursor_surface);
    if (bridge->pointer) wl_pointer_destroy(bridge->pointer);
    nested_finished(bridge, bridge->device);
    if (bridge->control) zwlr_data_control_manager_v1_destroy(bridge->control);
    if (bridge->seat) wl_seat_destroy(bridge->seat);
    if (bridge->decoration_manager)
        zxdg_decoration_manager_v1_destroy(bridge->decoration_manager);
    if (bridge->layers) {
        if (zwlr_layer_shell_v1_get_version(bridge->layers) >= ZWLR_LAYER_SHELL_V1_DESTROY_SINCE_VERSION)
            zwlr_layer_shell_v1_destroy(bridge->layers);
        else
            wl_proxy_destroy((struct wl_proxy *)bridge->layers);
    }
    if (bridge->shell) xdg_wm_base_destroy(bridge->shell);
    if (bridge->shm) wl_shm_destroy(bridge->shm);
    if (bridge->compositor) wl_compositor_destroy(bridge->compositor);
    if (bridge->registry) wl_registry_destroy(bridge->registry);
    if (bridge->display) wl_display_disconnect(bridge->display);
    free(bridge);
}
