#define _GNU_SOURCE
#include "export.h"
#include "xdg-decoration-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>

struct x12_export {
    struct x12_x11 *x11;
    struct wl_event_source *timer;
    pid_t session_pid;
    char socket_name[256];
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *shell;
    struct zxdg_decoration_manager_v1 *decoration_manager;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct wl_list views, buffers;
    struct export_view *pointer_view, *keyboard_view;
    double x, y;
    uint32_t mods;
    unsigned buttons;
};

struct export_view {
    struct wl_list link;
    struct x12_export *bridge;
    uint32_t id;
    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_toplevel *toplevel;
    struct zxdg_toplevel_decoration_v1 *decoration;
    int width, height, requested_width, requested_height;
    char *title, *app_id;
    uint64_t generation;
    bool configured, seen, drawn;
};

struct export_buffer {
    struct wl_list link;
    struct wl_buffer *buffer;
    struct export_view *view;
};

static void buffer_release(void *data, struct wl_buffer *buffer)
{
    struct export_buffer *item = data;
    wl_buffer_destroy(buffer);
    wl_list_remove(&item->link);
    free(item);
}
static const struct wl_buffer_listener buffer_listener = {.release = buffer_release};

static void surface_configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
    struct export_view *view = data;
    xdg_surface_ack_configure(surface, serial);
    view->configured = true;
    if (view->requested_width > 0 && view->requested_height > 0)
        x12_x11_export_resize(view->bridge->x11, view->id, view->requested_width, view->requested_height);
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
    if (view)
        x12_x11_export_input(bridge->x11, view->id, kind, time, code, pressed,
                            bridge->x, bridge->y, bridge->mods, bridge->buttons);
}
static void pointer_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y)
{
    (void)pointer; (void)serial;
    struct x12_export *bridge = data;
    bridge->pointer_view = wl_surface_get_user_data(surface);
    bridge->x = wl_fixed_to_double(x); bridge->y = wl_fixed_to_double(y);
    input(bridge, bridge->pointer_view, X12_POINTER_ENTER, 0, 0, false);
}
static void pointer_leave(void *data, struct wl_pointer *pointer, uint32_t serial, struct wl_surface *surface)
{
    (void)pointer; (void)serial; (void)surface;
    struct x12_export *bridge = data;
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
static void pointer_axis(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)pointer;
    struct x12_export *bridge = data;
    if (!value) return;
    uint32_t button = axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? (value < 0 ? 4 : 5) : (value < 0 ? 6 : 7);
    input(bridge, bridge->pointer_view, X12_POINTER_SCROLL, time, button, true);
    input(bridge, bridge->pointer_view, X12_POINTER_SCROLL, time, button, false);
}
static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter, .leave = pointer_leave, .motion = pointer_motion,
    .button = pointer_button, .axis = pointer_axis,
};
static void keyboard_keymap(void *data, struct wl_keyboard *keyboard, uint32_t format, int32_t fd, uint32_t size)
{ (void)data; (void)keyboard; (void)format; (void)size; close(fd); }
static void keyboard_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface, struct wl_array *keys)
{
    (void)keyboard; (void)serial; (void)keys;
    struct x12_export *bridge = data;
    bridge->keyboard_view = wl_surface_get_user_data(surface);
    if (bridge->keyboard_view) x12_x11_export_focus(bridge->x11, bridge->keyboard_view->id);
}
static void keyboard_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial, struct wl_surface *surface)
{
    (void)keyboard; (void)serial; (void)surface;
    struct x12_export *bridge = data;
    bridge->keyboard_view = NULL;
    x12_x11_export_focus(bridge->x11, 0);
}
static void keyboard_key(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time, uint32_t key, uint32_t state)
{
    (void)keyboard; (void)serial;
    struct x12_export *bridge = data;
    input(bridge, bridge->keyboard_view, X12_KEYBOARD_KEY, time, key, state == WL_KEYBOARD_KEY_STATE_PRESSED);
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
    .key = keyboard_key, .modifiers = keyboard_mods,
};
static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
    struct x12_export *bridge = data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !bridge->pointer) {
        bridge->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(bridge->pointer, &pointer_listener, bridge);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !bridge->keyboard) {
        bridge->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(bridge->keyboard, &keyboard_listener, bridge);
    }
}
static const struct wl_seat_listener seat_listener = {.capabilities = seat_caps};
static void registry_global(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
    (void)version;
    struct x12_export *bridge = data;
    if (!strcmp(interface, "wl_compositor")) bridge->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
    else if (!strcmp(interface, "wl_shm")) bridge->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    else if (!strcmp(interface, "xdg_wm_base")) {
        bridge->shell = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(bridge->shell, &shell_listener, bridge);
    } else if (!strcmp(interface, zxdg_decoration_manager_v1_interface.name) &&
               !bridge->decoration_manager) {
        bridge->decoration_manager = wl_registry_bind(registry, name,
            &zxdg_decoration_manager_v1_interface, 1);
    } else if (!strcmp(interface, "wl_seat") && !bridge->seat) {
        bridge->seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
        wl_seat_add_listener(bridge->seat, &seat_listener, bridge);
    }
}
static void registry_remove(void *data, struct wl_registry *registry, uint32_t name)
{ (void)data; (void)registry; (void)name; }
static const struct wl_registry_listener registry_listener = {.global = registry_global, .global_remove = registry_remove};

static void view_destroy(struct export_view *view)
{
    struct x12_export *bridge = view->bridge;
    if (bridge->pointer_view == view) bridge->pointer_view = NULL;
    if (bridge->keyboard_view == view) { bridge->keyboard_view = NULL; x12_x11_export_focus(bridge->x11, 0); }
    struct export_buffer *buffer;
    wl_list_for_each(buffer, &bridge->buffers, link) if (buffer->view == view) buffer->view = NULL;
    if (view->decoration)
        zxdg_toplevel_decoration_v1_destroy(view->decoration);
    xdg_toplevel_destroy(view->toplevel); xdg_surface_destroy(view->xdg); wl_surface_destroy(view->surface);
    wl_list_remove(&view->link); free(view->title); free(view->app_id); free(view);
}

void x12_export_window(struct x12_export *bridge, uint32_t id, int width, int height,
                       const char *title, const char *app_id, uint64_t generation)
{
    struct export_view *view, *candidate;
    view = NULL;
    wl_list_for_each(candidate, &bridge->views, link) if (candidate->id == id) { view = candidate; break; }
    if (!view) {
        view = calloc(1, sizeof(*view)); if (!view) return;
        view->bridge = bridge; view->id = id;
        view->surface = wl_compositor_create_surface(bridge->compositor);
        wl_surface_set_user_data(view->surface, view);
        view->xdg = xdg_wm_base_get_xdg_surface(bridge->shell, view->surface);
        xdg_surface_add_listener(view->xdg, &surface_listener, view);
        view->toplevel = xdg_surface_get_toplevel(view->xdg);
        xdg_toplevel_add_listener(view->toplevel, &toplevel_listener, view);
        if (bridge->decoration_manager) {
            view->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
                bridge->decoration_manager, view->toplevel);
            if (view->decoration) {
                zxdg_toplevel_decoration_v1_add_listener(view->decoration,
                    &decoration_listener, view);
                zxdg_toplevel_decoration_v1_set_mode(view->decoration,
                    ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
            }
        }
        wl_list_insert(&bridge->views, &view->link);
        wl_surface_commit(view->surface);
    }
    view->seen = true;
    if (!view->title || strcmp(view->title, title)) { free(view->title); view->title = strdup(title); xdg_toplevel_set_title(view->toplevel, title); }
    if (!view->app_id || strcmp(view->app_id, app_id)) { free(view->app_id); view->app_id = strdup(app_id); xdg_toplevel_set_app_id(view->toplevel, app_id); }
    if (!view->configured || (view->drawn && view->generation == generation && view->width == width && view->height == height)) return;
    if (width <= 0 || height <= 0 || (uint64_t)width * height > 8u * 1024 * 1024) return;
    unsigned busy = 0; struct export_buffer *buffer;
    wl_list_for_each(buffer, &bridge->buffers, link) if (buffer->view == view) ++busy;
    if (busy >= 2) return;
    size_t size = (size_t)width * height * 4;
    int fd = memfd_create("x12-export", MFD_CLOEXEC);
    if (fd < 0) return;
    if (ftruncate(fd, size) < 0) { close(fd); return; }
    uint32_t *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) { close(fd); return; }
    if (!x12_x11_export_draw(bridge->x11, id, pixels, width, height)) { munmap(pixels, size); close(fd); return; }
    buffer = calloc(1, sizeof(*buffer));
    if (!buffer) { munmap(pixels, size); close(fd); return; }
    struct wl_shm_pool *pool = wl_shm_create_pool(bridge->shm, fd, size);
    buffer->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool); munmap(pixels, size); close(fd);
    buffer->view = view;
    wl_list_insert(&bridge->buffers, &buffer->link);
    wl_buffer_add_listener(buffer->buffer, &buffer_listener, buffer);
    wl_surface_attach(view->surface, buffer->buffer, 0, 0);
    wl_surface_damage(view->surface, 0, 0, width, height);
    wl_surface_commit(view->surface);
    view->drawn = true; view->generation = generation; view->width = width; view->height = height;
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

static int tick(void *data)
{
    struct x12_export *bridge = data;
    if (!bridge->display && !connect_session(bridge)) {
        wl_event_source_timer_update(bridge->timer, 100);
        return 0;
    }
    if (bridge->display) {
        while (wl_display_prepare_read(bridge->display) != 0) {
            if (wl_display_dispatch_pending(bridge->display) < 0) goto disconnected;
        }
        struct pollfd fd = {.fd = wl_display_get_fd(bridge->display), .events = POLLIN};
        if (poll(&fd, 1, 0) > 0 && (fd.revents & POLLIN)) {
            if (wl_display_read_events(bridge->display) < 0) goto disconnected;
        } else wl_display_cancel_read(bridge->display);
        if (wl_display_dispatch_pending(bridge->display) < 0) goto disconnected;
        if (bridge->compositor && bridge->shm && bridge->shell) {
            struct export_view *view, *next;
            wl_list_for_each(view, &bridge->views, link) view->seen = false;
            x12_x11_export_refresh(bridge->x11, bridge);
            wl_list_for_each_safe(view, next, &bridge->views, link) if (!view->seen) view_destroy(view);
        }
        if (wl_display_flush(bridge->display) < 0 && errno != EAGAIN) goto disconnected;
    }
    wl_event_source_timer_update(bridge->timer, 16);
    return 0;
disconnected:
    bridge->socket_name[0] = 0;
    x12_x11_export_restore(bridge->x11);
    return 0;
}

struct x12_export *x12_export_create(struct x12_x11 *x11, struct wl_event_loop *loop, pid_t session_pid)
{
    if (session_pid <= 0) return NULL;
    struct x12_export *bridge = calloc(1, sizeof(*bridge)); if (!bridge) return NULL;
    bridge->x11 = x11; bridge->session_pid = session_pid;
    wl_list_init(&bridge->views); wl_list_init(&bridge->buffers);
    bridge->timer = wl_event_loop_add_timer(loop, tick, bridge);
    if (!bridge->timer) { x12_export_destroy(bridge); return NULL; }
    wl_event_source_timer_update(bridge->timer, 16);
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
    if (bridge->timer) wl_event_source_remove(bridge->timer);
    struct export_view *view, *next;
    wl_list_for_each_safe(view, next, &bridge->views, link) view_destroy(view);
    struct export_buffer *buffer, *next_buffer;
    wl_list_for_each_safe(buffer, next_buffer, &bridge->buffers, link) buffer_release(buffer, buffer->buffer);
    if (bridge->keyboard) wl_keyboard_destroy(bridge->keyboard);
    if (bridge->pointer) wl_pointer_destroy(bridge->pointer);
    if (bridge->seat) wl_seat_destroy(bridge->seat);
    if (bridge->decoration_manager)
        zxdg_decoration_manager_v1_destroy(bridge->decoration_manager);
    if (bridge->shell) xdg_wm_base_destroy(bridge->shell);
    if (bridge->shm) wl_shm_destroy(bridge->shm);
    if (bridge->compositor) wl_compositor_destroy(bridge->compositor);
    if (bridge->registry) wl_registry_destroy(bridge->registry);
    if (bridge->display) wl_display_disconnect(bridge->display);
    free(bridge);
}
