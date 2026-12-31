#define _GNU_SOURCE
#include "parent.h"
#include "../input/pointer.h"
#include "../input/scroll.h"
#include "damage.h"
#include "../wayland/presentation.h"
#include "presentation-client.h"
#include <time.h>
#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-client-protocol.h"
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct page {
    struct x12_parent *parent;
    struct wl_buffer *buffer;
    uint32_t *data;
    struct x12_pixels *image;
    int width, height;
    bool busy;
    pixman_region32_t stale;
};

struct whost {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_keyboard *keyboard;
    struct wl_pointer *pointer;
    struct xdg_wm_base *wm;
    struct wl_surface *surface;
    struct xdg_surface *xdg;
    struct xdg_toplevel *top;
    struct zxdg_decoration_manager_v1 *decorations;
    struct zxdg_toplevel_decoration_v1 *decoration;
    struct wl_callback *callback;
    struct wp_presentation *presentation;
    struct wl_list feedback;
    bool monotonic;
    struct page pages[3], *drawing;
    int width, height;
    uint32_t seat_id, source;
    struct x12_axis_frame axes[2];
    bool configured, closed;
};

/* Host presentation and wl_surface.frame are independent. In particular,
 * permission to draw the next frame may arrive before the previous result. */
struct host_feedback {
    struct wl_list link;
    struct wp_presentation_feedback *proxy;
    struct x12_presentation *timing;
    uint32_t sequence;
};

static void free_feedback(struct host_feedback *f)
{
    wl_list_remove(&f->link);
    wp_presentation_feedback_destroy(f->proxy);
    free(f);
}

static void sync_output(void *data, struct wp_presentation_feedback *proxy, struct wl_output *out)
{
    /* Nested clients bind X12's output, not the host's wl_output. */
    (void)data; (void)proxy; (void)out;
}

static void shown(void *data, struct wp_presentation_feedback *proxy, uint32_t hi, uint32_t lo,
                  uint32_t ns, uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo, uint32_t flags)
{
    (void)proxy;
    struct host_feedback *f = data;
    struct timespec when = {.tv_sec = ((uint64_t)hi << 32) | lo, .tv_nsec = ns};
    /* The parent's zero-copy flag applies to X12's window, not its clients. */
    flags &= WP_PRESENTATION_FEEDBACK_KIND_VSYNC | WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK |
             WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION;
    x12_presentation_complete(f->timing, f->sequence, &when, refresh,
                              ((uint64_t)seq_hi << 32) | seq_lo, flags);
    free_feedback(f);
}

static void skipped(void *data, struct wp_presentation_feedback *proxy)
{
    (void)proxy;
    struct host_feedback *f = data;
    x12_presentation_complete(f->timing, f->sequence, NULL, 0, 0, 0);
    free_feedback(f);
}

static void host_clock(void *data, struct wp_presentation *presentation, uint32_t clock_id)
{
    (void)presentation;
    struct whost *w = data;
    w->monotonic = clock_id == CLOCK_MONOTONIC;
}

static void request_timing(struct x12_parent *p)
{
    static const struct wp_presentation_feedback_listener listener = {
        .sync_output = sync_output, .presented = shown, .discarded = skipped,
    };
    struct whost *w = p->transport;
    if (!p->request_timing || !w->monotonic) return;
    struct host_feedback *f = calloc(1, sizeof(*f));
    if (!f) return;
    f->proxy = wp_presentation_feedback(w->presentation, w->surface);
    if (!f->proxy) {
        free(f);
        return;
    }
    f->sequence = p->sequence;
    f->timing = p->timing;
    wl_list_insert(&w->feedback, &f->link);
    wp_presentation_feedback_add_listener(f->proxy, &listener, f);
    p->host_timing = true;
}

static bool flush(struct x12_parent *p)
{
    struct whost *w = p->transport;
    int ret = wl_display_flush(w->display);
    if (ret < 0 && errno != EAGAIN) {
        x12_parent_quit(p);
        return false;
    }
    if (p->source) wl_event_source_fd_update(p->source,
        WL_EVENT_READABLE | (ret < 0 ? WL_EVENT_WRITABLE : 0));
    return true;
}

static int dispatch(int fd, uint32_t mask, void *data)
{
    (void)fd;
    struct x12_parent *p = data;
    struct whost *w = p->transport;
    if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) ||
        ((mask & WL_EVENT_READABLE) && wl_display_dispatch(w->display) < 0))
        x12_parent_quit(p);
    else flush(p);
    return 0;
}

/* A frame callback permits another submission. Only release permits reuse
 * of that particular page. These two events can arrive in either order. */
static void ready(struct x12_parent *p)
{
    struct whost *w = p->transport;
    if (w->callback) return;
    for (unsigned i = 0; i < 3; i++)
        if (!w->pages[i].busy) {
            x12_parent_frame(p, true);
            return;
        }
}

static void done(void *data, struct wl_callback *callback, uint32_t time)
{
    (void)time;
    struct x12_parent *p = data;
    struct whost *w = p->transport;
    wl_callback_destroy(callback);
    w->callback = NULL;
    ready(p);
}

static void release(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    struct page *page = data;
    page->busy = false;
    ready(page->parent);
}

static void discard(struct page *page)
{
    if (page->buffer) {
        wl_buffer_destroy(page->buffer);
        pixman_region32_fini(&page->stale);
    }
    x12_parent_drop(page->image);
    *page = (struct page){0};
}

static bool allocate(struct x12_parent *p, struct page *page, int width, int height)
{
    static const struct wl_buffer_listener listener = {.release = release};
    struct whost *w = p->transport;
    discard(page);
    int fd;
    page->image = x12_parent_page(width, height, &fd, &page->data);
    if (!page->image) return false;
    struct wl_shm_pool *pool = wl_shm_create_pool(w->shm, fd, width * height * 4);
    close(fd);
    if (pool) {
        page->buffer = wl_shm_pool_create_buffer(pool, 0, width, height,
                                                  width * 4, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
    }
    if (!page->buffer) {
        discard(page);
        return false;
    }
    pixman_region32_init_rect(&page->stale, 0, 0, width, height);
    page->parent = p;
    page->width = width;
    page->height = height;
    wl_buffer_add_listener(page->buffer, &listener, page);
    return true;
}

static struct x12_pixels *acquire(struct x12_parent *p, int width, int height,
                                   const pixman_region32_t *changed, pixman_region32_t *repaint)
{
    struct whost *w = p->transport;
    struct page *page = NULL;
    for (unsigned i = 0; i < 3; ++i) {
        if (w->pages[i].busy) continue;
        page = &w->pages[i];
        if (x12_parent_available(page->image)) break;
    }
    if (!page || w->callback) return NULL;
    if ((page->width != width || page->height != height || !x12_parent_available(page->image)) &&
        !allocate(p, page, width, height))
        return NULL;
    for (unsigned i = 0; i < 3; ++i) {
        struct page *slot = &w->pages[i];
        if (!slot->buffer) continue;
        if (slot->width != width || slot->height != height)
            pixman_region32_union_rect(&slot->stale, &slot->stale, 0, 0, slot->width, slot->height);
        else if (!pixman_region32_union(&slot->stale, &slot->stale, changed)) return NULL;
    }
    w->drawing = page;
    if (repaint) pixman_region32_copy(repaint, &page->stale);
    return page->image;
}

static bool show(struct x12_parent *p, const uint32_t *pixels, size_t stride, int width, int height,
                 const pixman_region32_t *changed)
{
    static const struct wl_callback_listener listener = {.done = done};
    struct whost *w = p->transport;
    if ((!w->drawing || w->drawing->data != pixels) &&
        !acquire(p, width, height, changed, NULL)) return false;
    struct page *page = w->drawing;
    w->drawing = NULL;
    if (pixels != page->data)
        x12_copy_damage(page->data, (size_t)width * 4, pixels, stride, &page->stale);
    w->callback = wl_surface_frame(w->surface);
    if (!w->callback) return false;
    wl_callback_add_listener(w->callback, &listener, p);
    page->busy = true;
    wl_surface_attach(w->surface, page->buffer, 0, 0);
    int count;
    const pixman_box32_t *boxes = pixman_region32_rectangles(&page->stale, &count);
    for (int i = 0; i < count; ++i)
        wl_surface_damage(w->surface, boxes[i].x1, boxes[i].y1,
                          boxes[i].x2 - boxes[i].x1, boxes[i].y2 - boxes[i].y1);
    pixman_region32_clear(&page->stale);
    request_timing(p);
    wl_surface_commit(w->surface);
    return flush(p);
}

static void enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                  struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y)
{
    (void)surface;
    wl_pointer_set_cursor(pointer, serial, NULL, 0, 0);
    x12_parent_motion(data, 0, wl_fixed_to_double(x), wl_fixed_to_double(y));
}

static void leave(void *data, struct wl_pointer *pointer, uint32_t serial, struct wl_surface *s)
{
    (void)pointer; (void)serial; (void)s;
    x12_parent_release(data, false);
}

static void motion(void *data, struct wl_pointer *pointer, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)pointer;
    x12_parent_motion(data, time, wl_fixed_to_double(x), wl_fixed_to_double(y));
}

static void button(void *data, struct wl_pointer *pointer, uint32_t serial,
                   uint32_t time, uint32_t code, uint32_t state)
{
    (void)pointer; (void)serial;
    x12_parent_button(data, time, code, state == WL_POINTER_BUTTON_STATE_PRESSED);
}

static void pointer_frame(void *data, struct wl_pointer *pointer)
{
    (void)pointer;
    struct x12_parent *p = data;
    struct whost *w = p->transport;
    bool scroll = false;
    for (unsigned i = 0; i < 2; i++) {
        struct x12_axis_frame *a = &w->axes[i];
        if (a->active)
            x12_pointer_axis(p->server, a->time, i, a->delta, a->units, w->source, a->direction);
        if (a->stopped)
            x12_pointer_axis(p->server, a->stop_time, i, 0, 0, w->source, 0);
        scroll |= a->active || a->stopped;
    }
    if (scroll) x12_pointer_frame(p->server);
    memset(w->axes, 0, sizeof(w->axes));
    w->source = WL_POINTER_AXIS_SOURCE_WHEEL;
}

static void axis(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t id, wl_fixed_t value)
{
    struct whost *w = ((struct x12_parent *)data)->transport;
    if (id > 1) return;
    w->axes[id].delta += wl_fixed_to_double(value);
    w->axes[id].active = true;
    w->axes[id].time = time;
    if (wl_pointer_get_version(pointer) < 5) pointer_frame(data, pointer);
}

static void source(void *data, struct wl_pointer *pointer, uint32_t type)
{
    (void)pointer;
    struct whost *w = ((struct x12_parent *)data)->transport;
    w->source = type;
}

static void stop(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t id)
{
    (void)pointer;
    struct whost *w = ((struct x12_parent *)data)->transport;
    if (id > 1) return;
    w->axes[id].stopped = true;
    w->axes[id].stop_time = time;
}

static void value120(void *data, struct wl_pointer *pointer, uint32_t id, int32_t value)
{
    (void)pointer;
    struct whost *w = ((struct x12_parent *)data)->transport;
    if (id <= 1) x12_axis_units(&w->axes[id], value);
}

static void discrete(void *data, struct wl_pointer *pointer, uint32_t id, int32_t value)
{
    (void)pointer;
    struct whost *w = ((struct x12_parent *)data)->transport;
    if (id <= 1) x12_axis_units(&w->axes[id], (int64_t)value * 120);
}

static void direction(void *data, struct wl_pointer *pointer, uint32_t id, uint32_t value)
{
    (void)pointer;
    struct whost *w = ((struct x12_parent *)data)->transport;
    if (id <= 1) w->axes[id].direction = value;
}

static void keymap(void *data, struct wl_keyboard *kb, uint32_t format, int fd, uint32_t size)
{
    (void)kb;
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 1) {
        char *str = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (str != MAP_FAILED) {
            struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
            if (ctx) {
                struct xkb_keymap *map = xkb_keymap_new_from_buffer(ctx, str, size - 1,
                    XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
                x12_parent_keymap(data, map);
                xkb_keymap_unref(map);
                xkb_context_unref(ctx);
            }
            munmap(str, size);
        }
    }
    close(fd);
}

static void key_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                      struct wl_surface *surface, struct wl_array *keys)
{
    (void)kb; (void)serial; (void)surface;
    uint32_t *code;
    wl_array_for_each(code, keys) x12_parent_key(data, 0, *code, true);
}

static void key_leave(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *s)
{
    (void)kb; (void)serial; (void)s;
    x12_parent_release(data, true);
}

static void key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
                uint32_t code, uint32_t state)
{
    (void)kb; (void)serial;
    x12_parent_key(data, time, code, state == WL_KEYBOARD_KEY_STATE_PRESSED);
}

static void modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                      uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group)
{
    (void)kb; (void)serial;
    x12_parent_modifiers(data, depressed, latched, locked, group);
}

static void repeat(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay)
{
    (void)kb;
    x12_parent_repeat(data, rate, delay);
}

static void capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    static const struct wl_keyboard_listener keys = {
        .keymap = keymap, .enter = key_enter, .leave = key_leave,
        .key = key, .modifiers = modifiers, .repeat_info = repeat,
    };
    static const struct wl_pointer_listener mouse = {
        .enter = enter, .leave = leave, .motion = motion, .button = button,
        .axis = axis, .axis_source = source, .axis_discrete = discrete, .axis_stop = stop,
        .axis_value120 = value120, .axis_relative_direction = direction, .frame = pointer_frame,
    };
    struct whost *w = ((struct x12_parent *)data)->transport;
    if (caps & WL_SEAT_CAPABILITY_POINTER) {
        if (!w->pointer) {
            w->pointer = wl_seat_get_pointer(seat);
            wl_pointer_add_listener(w->pointer, &mouse, data);
        }
    } else if (w->pointer) {
        x12_parent_release(data, false);
        memset(w->axes, 0, sizeof(w->axes));
        w->source = WL_POINTER_AXIS_SOURCE_WHEEL;
        if (wl_pointer_get_version(w->pointer) >= 3) wl_pointer_release(w->pointer);
        else wl_pointer_destroy(w->pointer);
        w->pointer = NULL;
    }
    if (caps & WL_SEAT_CAPABILITY_KEYBOARD) {
        if (!w->keyboard) {
            w->keyboard = wl_seat_get_keyboard(seat);
            wl_keyboard_add_listener(w->keyboard, &keys, data);
        }
    } else if (w->keyboard) {
        x12_parent_release(data, true);
        if (wl_keyboard_get_version(w->keyboard) >= 3) wl_keyboard_release(w->keyboard);
        else wl_keyboard_destroy(w->keyboard);
        w->keyboard = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data; (void)seat; (void)name;
}

static void ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static void global(void *data, struct wl_registry *registry, uint32_t id,
                   const char *name, uint32_t version)
{
    static const struct wl_seat_listener seat_events = {.capabilities = capabilities, .name = seat_name};
    static const struct xdg_wm_base_listener wm_events = {.ping = ping};
    struct whost *w = ((struct x12_parent *)data)->transport;
    if (!strcmp(name, "wl_compositor") && !w->compositor)
        w->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 1);
    else if (!strcmp(name, "wl_shm") && !w->shm)
        w->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    else if (!strcmp(name, "wp_presentation") && !w->presentation) {
        static const struct wp_presentation_listener listener = {.clock_id = host_clock};
        w->presentation = wl_registry_bind(registry, id, &wp_presentation_interface, 1);
        if (w->presentation) wp_presentation_add_listener(w->presentation, &listener, w);
    } else if (!strcmp(name, "xdg_wm_base") && !w->wm) {
        w->wm = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(w->wm, &wm_events, data);
    } else if (!strcmp(name, "zxdg_decoration_manager_v1") && !w->decorations)
        w->decorations = wl_registry_bind(registry, id, &zxdg_decoration_manager_v1_interface, 1);
    else if (!strcmp(name, "wl_seat") && !w->seat) {
        w->seat_id = id;
        w->seat = wl_registry_bind(registry, id, &wl_seat_interface, version < 9 ? version : 9);
        wl_seat_add_listener(w->seat, &seat_events, data);
    }
}

static void removed(void *data, struct wl_registry *registry, uint32_t id)
{
    (void)registry;
    struct whost *w = ((struct x12_parent *)data)->transport;
    if (w->seat && w->seat_id == id) {
        capabilities(data, w->seat, 0);
        wl_seat_destroy(w->seat);
        w->seat = NULL;
    }
}

static void configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
    struct x12_parent *p = data;
    struct whost *w = p->transport;
    xdg_surface_ack_configure(surface, serial);
    w->configured = true;
    x12_parent_resize(p, w->width, w->height);
}

static void size(void *data, struct xdg_toplevel *top, int32_t width, int32_t height,
                 struct wl_array *states)
{
    (void)top; (void)states;
    struct whost *w = ((struct x12_parent *)data)->transport;
    if (width > 0) w->width = width;
    if (height > 0) w->height = height;
}

static void closed(void *data, struct xdg_toplevel *top)
{
    (void)top;
    struct whost *w = ((struct x12_parent *)data)->transport;
    w->closed = true;
    x12_parent_quit(data);
}

static void decoration_mode(void *data, struct zxdg_toplevel_decoration_v1 *decoration, uint32_t mode)
{
    (void)data; (void)decoration; (void)mode;
}

static void finish(struct x12_parent *p)
{
    struct whost *w = p->transport;
    struct host_feedback *f, *tmp;
    wl_list_for_each_safe(f, tmp, &w->feedback, link) free_feedback(f);
    if (w->presentation) wp_presentation_destroy(w->presentation);
    if (w->callback) wl_callback_destroy(w->callback);
    if (w->decoration) zxdg_toplevel_decoration_v1_destroy(w->decoration);
    if (w->decorations) zxdg_decoration_manager_v1_destroy(w->decorations);
    if (w->top) xdg_toplevel_destroy(w->top);
    if (w->xdg) xdg_surface_destroy(w->xdg);
    if (w->surface) wl_surface_destroy(w->surface);
    if (w->wm) xdg_wm_base_destroy(w->wm);
    if (w->pointer) wl_pointer_destroy(w->pointer);
    if (w->keyboard) wl_keyboard_destroy(w->keyboard);
    if (w->seat) wl_seat_destroy(w->seat);
    if (w->compositor) wl_compositor_destroy(w->compositor);
    for (unsigned i = 0; i < 3; ++i) discard(&w->pages[i]);
    if (w->shm) wl_shm_destroy(w->shm);
    if (w->registry) wl_registry_destroy(w->registry);
    if (w->display) wl_display_disconnect(w->display);
    free(w);
}

bool x12_parent_open_wayland(struct x12_parent *p, struct wl_event_loop *loop)
{
    static const struct wl_registry_listener registry = {.global = global, .global_remove = removed};
    static const struct xdg_surface_listener surface = {.configure = configure};
    static const struct xdg_toplevel_listener top = {.configure = size, .close = closed};
    static const struct zxdg_toplevel_decoration_v1_listener decorations = {.configure = decoration_mode};
    struct whost *w = calloc(1, sizeof(*w));
    if (!w) return false;
    wl_list_init(&w->feedback);
    p->transport = w;
    p->close = finish;
    p->present = show;
    p->acquire = acquire;
    w->display = wl_display_connect(NULL);
    if (!w->display) return false;
    w->registry = wl_display_get_registry(w->display);
    wl_registry_add_listener(w->registry, &registry, p);
    if (wl_display_roundtrip(w->display) < 0 || !w->wm || !w->compositor || !w->shm) return false;
    w->surface = wl_compositor_create_surface(w->compositor);
    w->xdg = xdg_wm_base_get_xdg_surface(w->wm, w->surface);
    xdg_surface_add_listener(w->xdg, &surface, p);
    w->top = xdg_surface_get_toplevel(w->xdg);
    xdg_toplevel_add_listener(w->top, &top, p);
    xdg_toplevel_set_title(w->top, "X12");
    xdg_toplevel_set_app_id(w->top, "x12");
    if (w->decorations) {
        w->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(w->decorations, w->top);
        zxdg_toplevel_decoration_v1_add_listener(w->decoration, &decorations, p);
        zxdg_toplevel_decoration_v1_set_mode(w->decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    wl_surface_commit(w->surface);
    while (!w->configured && !w->closed)
        if (wl_display_dispatch(w->display) < 0) return false;
    p->source = wl_event_loop_add_fd(loop, wl_display_get_fd(w->display),
                                     WL_EVENT_READABLE, dispatch, p);
    return !w->closed && p->source && flush(p);
}
