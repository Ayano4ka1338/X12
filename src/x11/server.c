#define _GNU_SOURCE
#include "../output/frame.h"
#include "../output/fbdev.h"
#include "../core/geometry.h"
#include "../output/scene.h"
#include "server.h"
#include "atoms.h"
#include "colors.h"
#include "keyboard.h"
#include "font.h"
#include "properties.h"
#include "../core/window.h"
#include "../core/i3_ipc.h"
#include "../output/modes.h"
#include "../core/pixels.h"
#include "../wayland/export.h"

#include <X11/X.h>
#include <X11/Xatom.h>
#include <X11/Xproto.h>
#include <X11/extensions/randr.h>
#include <X11/extensions/render.h>
#include <X11/extensions/XKB.h>
#include <X11/extensions/XI.h>
#include <X11/extensions/XIproto.h>
#include <X11/extensions/XI2proto.h>
#include <X11/extensions/XResproto.h>
#include <X11/extensions/shmproto.h>
#include <sys/shm.h>
#include <X11/extensions/syncproto.h>
#include <X11/extensions/presenttokens.h>
#include <GL/glxproto.h>
#include <GL/glxtokens.h>
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <X11/extensions/dri3proto.h>
#include <linux/dma-buf.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <endian.h>
#include <errno.h>
#include <fnmatch.h>
#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include "../input/seat.h"
#include "../input/pointer.h"
#include <wlr/util/box.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>

enum {
    X11_RANDR = 128,
    X11_RANDR_EVENT = 66,
    X11_RANDR_ERROR = 128,
    X11_SYNC = 129,
    X11_SYNC_EVENT = 64,
    X11_SYNC_ERROR = 132,
    X11_MAX_SYNC_OBJECTS = 256,
    X11_PRESENT = 131,
    X11_XRES = 132,
    X11_SHM = 133,
    X11_XINPUT = 134,
    X11_RENDER = 136,
    X11_BIG_REQUESTS = 137,
    X11_DRI3 = 138,
    X11_RENDER_ERROR = 175,
    X11_XKB = 135,
    /* GLX registers all 17 event slots starting at X11_GLX_EVENT. */
    X11_XKB_EVENT = 68,
    X11_SHM_EVENT = 100,
    X11_SHM_ERROR = 160,
    X11_MAX_SEGMENTS = 64,
    X11_GLX = 130,
    /* GLX loaders install wire event handlers relative to this base.
     * Zero would replace core keyboard, pointer and focus handlers. */
    X11_GLX_EVENT = 80,
    X11_GLX_ERROR = 144,
    X11_FBCONFIG = 0x110,
    X11_SINGLE_FBCONFIG = 0x111,
    X11_SINGLE_VISUAL = 0x112,
    X11_ROOT = 0x100,
    X11_COLORMAP = 0x101,
    X11_VISUAL = 0x102,
    X11_MAX_REQUEST = 65535 * 4,
    X11_MAX_BIG_REQUEST = 32 * 1024 * 1024,
    X11_BIG_IMAGE_HEADER = 28,
    X11_MAX_CLIENTS = 128,
    X11_MAX_GCS = 64,
    X11_MAX_FONTS = 32,
    X11_MAX_CURSORS = 4096,
    X11_MAX_PIXMAPS = 4096,
    X11_MAX_WINDOWS = 512,
    X11_MAX_KEY_GRABS = 1024,
    X11_MAX_BACKING_PIXELS = 64 * 1024 * 1024,
    X11_MAX_PBUFFER_SIDE = 16384,
    X11_MAX_DRAW_PIXELS = 16 * 1024 * 1024,
    X11_ID_MASK = 0x000fffff,
};

struct x11_selection {
    struct x11_window *owner;
    struct x11_client *client;
    uint32_t atom, time;
};

struct x11_sync_counter {
    struct x11_client *owner;
    uint32_t id;
    int64_t value;
};

struct x11_sync_fence {
    struct x11_client *owner;
    uint32_t id;
    bool triggered;
};

struct x11_sync_alarm {
    struct x11_client *owner;
    uint32_t id, counter, value_type, test_type;
    bool event_clients[X11_MAX_CLIENTS];
    int64_t wait_value, threshold, delta;
    uint8_t state;
};

struct x11_pointer_event {
    struct wl_list link;
    struct x12_input_event event;
    uint32_t window;
};

struct x11_outline {
    struct x11_client *owner;
    struct wlr_scene_buffer *node;
    struct x12_pixels *pixels;
    uint32_t *base;
    size_t visible;
    bool pending;
};

struct x12_x11 {
    uint8_t xkb_state[5];
    struct x11_outline outline;
    struct wl_event_loop *loop;
    struct wl_listener layout_change;
    uint16_t width, height, mm_width, mm_height;
    uint32_t config_time, refresh;
    char render_node[128];
    uint64_t msc_base, msc_epoch;
    struct wl_event_source *listener, *abstract_listener, *visibility_idle;
    struct wl_list clients, windows, roots, root_properties, pixmaps, pending_pixels, event_clients;
    struct x11_atoms atoms;
    struct clip_state *clips;
    struct x11_selection selections[64];
    struct x11_sync_counter sync_counters[X11_MAX_SYNC_OBJECTS];
    struct x11_sync_alarm sync_alarms[X11_MAX_SYNC_OBJECTS];
    struct x11_sync_fence sync_fences[X11_MAX_SYNC_OBJECTS];
    struct x11_bitmap_font fonts[X11_FONT_COUNT];
    struct xkb_keymap *default_keymap;
    bool configured_keymap;
    struct x12_server *compositor;
    struct x11_client *keyboard_grab_owner, *server_grab_owner;
    struct x11_window *root_grab_window;
    struct x11_window *export_pointer_grab;
    struct wl_list frozen_pointer_events;
    unsigned frozen_pointer_count;
    struct x11_window *sync_pointer_grab;
    struct x11_window *focus_return;
    struct x12_input_event passive_press;
    struct x11_client *sync_pointer_owner;
    bool keyboard_pointer_freeze;
    uint32_t sync_pointer_time;
    bool pointer_frozen, pointer_freeze_on_button;
    struct x11_client *bridge_owner;
    struct x12_export *export;
    uint32_t export_focus, export_hover;
    double export_pointer_x, export_pointer_y;
    uint32_t next_bridge_id;
    struct x11_key_grab *key_grabs;
    uint32_t keyboard_grab_time;
    uint32_t keyboard_grab_window, xi_keyboard_events;
    uint8_t keyboard_grab_keycode;
    bool keyboard_passive_grab;
    unsigned window_count, pixmap_count;
    bool debug;
    bool sync_enabled;
    size_t backing_pixels, reply_bytes, input_bytes, property_bytes;
    unsigned client_count;
    bool slots[X11_MAX_CLIENTS];
    int fd, abstract_fd, display;
    struct sockaddr_un address;
};

struct x11_button_grab {
    struct x11_client *client;
    uint16_t modifiers, mask;
    uint8_t button;
    bool owner_events, synchronous;
    uint32_t confine, xi_events;
};

struct x11_key_grab {
    struct x11_client *client;
    uint32_t window;
    uint16_t modifiers;
    uint8_t keycode;
    uint32_t xi_events;
};

struct x11_window {
    struct x12_window view;
    struct x11_client *owner;
    struct x11_window *parent;
    struct x12_window *wayland;
    struct wl_list link, properties, children, sibling;
    struct wlr_scene_buffer *background, *border;
    struct wlr_scene_buffer *content;
    struct x12_pixels *pixels, *previous, *spare;
    unsigned upload_rows, observed_rows;
    struct wl_list pending_link;
    struct wlr_box damage;
    struct x11_pixmap *background_tile;
    uint32_t id, background_pixel, border_pixel, dont_propagate, colormap, visual;
    bool save_set[X11_MAX_CLIENTS];
    uint32_t drag_target;
    struct wlr_box drag_start;
    unsigned drag_edges;
    int drag_root_x, drag_root_y;
    bool dragging;
    uint64_t export_generation;
    uint32_t export_popup_parent;
    double export_pointer_offset_x, export_pointer_offset_y;
    bool export_pointer_offset_valid;
    uint32_t events[X11_MAX_CLIENTS];
    uint32_t xi_masks[X11_MAX_CLIENTS][6];
    struct x11_button_grab grabs[32], active_grab;
    int16_t x, y;
    uint16_t width, height;
    uint16_t border_width;
    uint8_t bit_gravity, win_gravity, visibility;
    bool visibility_valid, awaiting_repaint;
    bool mapped, client_frame, positioned, override_redirect, input_only, background_none, pixels_pending, exported;
};

struct x11_pixmap {
    struct wl_list link;
    struct x12_x11 *server;
    struct x11_client *owner;
    unsigned references;
    uint32_t id;
    uint16_t width, height;
    uint8_t depth, retained;
    int dma_fd;
    struct x12_pixels *pixels;
};

struct x11_gc {
    uint32_t id, foreground, background, plane_mask;
    uint8_t function, fill_style, fill_rule, subwindow_mode;
    struct x11_pixmap *stipple, *tile, *clip_mask;
    uint16_t line_width;
    uint8_t cap_style;
    int16_t clip_x, clip_y, tile_x, tile_y;
    unsigned clip_count;
    bool clip_enabled;
    struct wlr_box clip_rects[128];
    unsigned font_index;
    bool graphics_exposures;
};

struct x11_font_resource {
    uint32_t id;
    bool cursor_font;
    unsigned index;
};

struct x11_cursor_resource {
    uint32_t id;
    const char *name;
};

struct x11_segment {
    uint32_t id;
    uint8_t *data;
    size_t bytes;
    bool read_only;
};

struct x11_client {
    struct x12_x11 *server;
    struct wl_event_source *source;
    struct wl_list link, event_link;
    uint32_t interest;
    int received_fd, reply_fd;
    struct {
        struct wl_event_source *source;
        struct x11_pixmap *pixmap;
        uint32_t window, serial;
        uint64_t target;
    } presentation;
    int fd;
    unsigned slot;
    pid_t pid;
    bool established, big_endian, closing;
    uint8_t close_down_mode;
    uint16_t sequence;
    struct render_resource *render;
    size_t render_bytes;
    uint32_t xkb_flags;
    uint16_t xkb_state_events, xkb_map_events, xkb_new_events;
    uint32_t root_events;
    uint32_t xi_masks[6];
    uint32_t randr_window;
    uint16_t randr_mask;
    int32_t sync_priority;
    uint32_t *sync_wait_fences;
    size_t sync_wait_count;
    struct x11_segment segments[X11_MAX_SEGMENTS];
    struct x11_gc graphics_contexts[X11_MAX_GCS];
    struct glx_resource {
        uint32_t id, window, config;
        struct x11_pixmap *pbuffer;
        bool preserved, largest;
    } glx[256];
    struct present_subscription { uint32_t id, window, mask; } present[256];
    uint32_t colormaps[32];
    struct x11_font_resource fonts[X11_MAX_FONTS];
    struct x11_cursor_resource *cursors;
    size_t cursor_capacity;
    bool big_requests;
    struct x12_pixels *incoming;
    size_t input_size, input_capacity;
    uint8_t *input;
    size_t output_size, output_sent;
    uint8_t initial_output[32 + 3 * 1024 * 1024];
    uint8_t *output;
    size_t output_capacity;
};

static uint16_t get16(const struct x11_client *client, const uint8_t *p)
{
    if (client->big_endian)
        return (uint16_t)p[0] << 8 | p[1];
    return (uint16_t)p[1] << 8 | p[0];
}

static void put16(const struct x11_client *client, uint8_t *p, uint16_t value)
{
    p[client->big_endian ? 1 : 0] = value;
    p[client->big_endian ? 0 : 1] = value >> 8;
}

static uint32_t get32(const struct x11_client *client, const uint8_t *p)
{
    uint32_t first = get16(client, p);
    uint32_t second = get16(client, p + 2);
    return client->big_endian ? first << 16 | second : second << 16 | first;
}

static void put32(const struct x11_client *client, uint8_t *p, uint32_t value)
{
    put16(client, p, client->big_endian ? value >> 16 : value);
    put16(client, p + 2, client->big_endian ? value : value >> 16);
}

static size_t padded(size_t size)
{
    return (size + 3) & ~(size_t)3;
}

static void structure_event(struct x11_window *window, uint8_t type);
static void release_pointer_grab(struct x11_window *window);
static uint64_t monotonic_ms(void);
static void pixmap_unref(struct x11_pixmap *pixmap);
static void cancel_presentation(struct x11_client *client);
static struct render_resource *render_find(struct x11_client *, uint32_t);
static void render_cleanup(struct x11_client *, uint32_t);
static void initialize_window_background(struct x11_window *window);
static bool resize_window_pixels(struct x11_window *window, uint16_t width, uint16_t height,
                                 int dx, int dy, struct wlr_box *preserved);
static uint32_t window_event_mask(const struct x11_window *window);

static const uint32_t propagating_events = KeyPressMask | KeyReleaseMask |
    ButtonPressMask | ButtonReleaseMask | PointerMotionMask | ButtonMotionMask |
    Button1MotionMask | Button2MotionMask | Button3MotionMask |
    Button4MotionMask | Button5MotionMask;

static void drop_page(struct x11_window *window, struct x12_pixels **page)
{
    if (!*page) return;
    struct wlr_buffer *buffer = &(*page)->buffer;
    window->owner->server->backing_pixels -= (size_t)buffer->width * buffer->height;
    x12_pixels_unref(*page);
    *page = NULL;
}

static void drop_previous(struct x11_window *window)
{
    drop_page(window, &window->spare);
    drop_page(window, &window->previous);
    window->upload_rows = window->observed_rows = 0;
}

static void clear_window_pixels(struct x11_window *window)
{
    drop_previous(window);
    if (window->pending_link.next) {
        wl_list_remove(&window->pending_link);
        wl_list_init(&window->pending_link);
    }
    window->damage = (struct wlr_box){0};
    window->awaiting_repaint = false;
    if (!window->pixels)
        return;
    window->owner->server->backing_pixels -=
        (size_t)window->pixels->buffer.width * window->pixels->buffer.height;
    wlr_scene_node_destroy(&window->content->node);
    x12_pixels_unref(window->pixels);
    window->content = NULL;
    window->pixels = NULL;
    window->pixels_pending = false;
}

static void export_damage(struct x11_window *window)
{
    if (!window) return;
    while (window->parent) window = window->parent;
    window->export_generation++;
    x12_export_schedule(window->owner->server->export);
}

static bool window_descends_from(const struct x11_window *window,
                                  const struct x11_window *ancestor)
{
    for (const struct x11_window *parent = window; parent; parent = parent->parent) {
        if (parent == ancestor)
            return true;
    }
    return false;
}

/* X11 coordinates are relative to the inside of the parent's border.
 * They remain valid while a window is hidden or exported to another display. */
static bool window_origin(const struct x11_window *window, int *x, int *y)
{
    bool visible = true;
    *x = *y = 0;
    for (; window; window = window->parent) {
        *x += window->x + window->border_width;
        *y += window->y + window->border_width;
        visible &= window->mapped;
    }
    return visible;
}

static bool window_viewable(const struct x11_window *window)
{
    for (const struct x11_window *parent = window; parent; parent = parent->parent) {
        if (!parent->mapped)
            return false;
    }
    return true;
}

static void clear_frozen_pointer_events(struct x12_x11 *server);

static void release_keyboard_grab(struct x12_x11 *server)
{
    if (server->keyboard_pointer_freeze) {
        server->keyboard_pointer_freeze = false;
        server->pointer_frozen = false;
        server->pointer_freeze_on_button = false;
        server->sync_pointer_grab = NULL;
        server->sync_pointer_owner = NULL;
        clear_frozen_pointer_events(server);
    }
    if (server->keyboard_grab_owner) x12_export_schedule(server->export);
    server->keyboard_grab_owner = NULL;
    server->keyboard_grab_window = 0;
    server->xi_keyboard_events = 0;
    server->keyboard_grab_keycode = 0;
    server->keyboard_passive_grab = false;
    server->compositor->keyboard_grab = NULL;
}

static void hide_window(struct x11_window *window)
{
    window->export_popup_parent = 0;
    struct x12_x11 *server = window->owner->server;
    struct x12_server *compositor = server->compositor;
    if (compositor->keyboard_grab) {
        struct x11_window *grabbed = wl_container_of(compositor->keyboard_grab, grabbed, view);
        if (window_descends_from(grabbed, window))
            release_keyboard_grab(server);
    }
    /* A reparenting WM keeps its client active while an unmanaged overlay
     * has keyboard focus. Restore that exact client before generic scene
     * fallback can select the WM frame or clear the keyboard seat. */
    struct x11_window *restore = server->focus_return;
    if (restore && window_descends_from(restore, window)) {
        server->focus_return = NULL;
    } else if (restore && compositor->focused == &window->view && window->override_redirect) {
        server->focus_return = NULL;
        if (window_viewable(restore) && !restore->owner->closing)
            x12_window_set_focus(compositor, restore->wayland ? restore->wayland : &restore->view);
    }
    x12_window_hide(&window->view);
    struct x11_window *child;
    wl_list_for_each(child, &server->windows, link) {
        if (child->wayland && compositor->focused == child->wayland &&
            window_descends_from(child, window)) {
            x12_window_set_focus(compositor, NULL);
            break;
        }
    }
    wl_list_for_each(child, &window->owner->server->windows, link) {
        if (child != window && window_descends_from(child, window) &&
            (compositor->focused == &child->view || compositor->pointer_grab == &child->view)) {
            x12_window_hide(&child->view);
            wlr_scene_node_set_enabled(&child->view.tree->node, child->mapped);
        }
    }
}

/* The resource registry is independent of stacking order. Each X11 parent
 * owns a bottom-to-top list containing only its direct children. */
static struct wl_list *children_of(struct x12_x11 *server, struct x11_window *parent)
{
    return parent ? &parent->children : &server->roots;
}

static void attach_window(struct x11_window *window, struct x11_window *parent)
{
    struct x12_window *view = &window->view;
    struct wlr_scene_tree *tree = parent ? parent->view.tree : view->server->windows;
    window->parent = parent;
    wl_list_insert(children_of(window->owner->server, parent)->prev, &window->sibling);
    if (view->tree->node.parent != tree)
        wlr_scene_node_reparent(&view->tree->node, tree);
    else
        x12_scene_stack(&view->tree->node, NULL, X12_ABOVE);
}

static bool overlaps(const struct x11_window *a, const struct x11_window *b)
{
    if (!a->mapped || !b->mapped || a->input_only || b->input_only) return false;
    struct wlr_box first = {a->x, a->y, a->width + 2 * a->border_width,
                            a->height + 2 * a->border_width};
    struct wlr_box second = {b->x, b->y, b->width + 2 * b->border_width,
                             b->height + 2 * b->border_width};
    return x12_box_intersection(&first, &first, &second);
}

static bool restack(struct x11_window *window, struct x11_window *sibling, unsigned mode)
{
    struct wl_list *stack = children_of(window->owner->server, window->parent);
    if (mode != Above && mode != Below) {
        if (!window->mapped || window->input_only) return false;
        bool above = false, obscured = false, obscures = false;
        struct x11_window *other;
        wl_list_for_each(other, stack, sibling) {
            if (other == window) {
                above = true;
                continue;
            }
            if ((sibling && other != sibling) || !overlaps(window, other)) continue;
            if (above) obscured = true;
            else obscures = true;
        }
        if (mode != BottomIf && obscured) mode = Above;
        else if (mode != TopIf && obscures) mode = Below;
        else return false;
        sibling = NULL;
    }

    struct wl_list *after;
    if (sibling)
        after = mode == Above ? &sibling->sibling : sibling->sibling.prev;
    else
        after = mode == Above ? stack->prev : stack;
    bool changed = after != &window->sibling && after != window->sibling.prev;
    if (changed) {
        wl_list_remove(&window->sibling);
        wl_list_insert(after, &window->sibling);
    } else if (sibling || window->parent) {
        return false;
    }

    /* A root may cross native Wayland windows even when XQueryTree stays
     * unchanged. A lowered child must stay above its parent's own pixels. */
    if (!sibling && window->parent && mode == Below)
        sibling = wl_container_of(window->sibling.next, sibling, sibling);
    x12_scene_stack(&window->view.tree->node, sibling ? &sibling->view.tree->node : NULL,
                    mode == Above ? X12_ABOVE : X12_BELOW);
    return changed;
}

static void raise_window(struct x12_window *view)
{
    struct x11_window *window = wl_container_of(view, window, view);
    if (restack(window, NULL, Above)) structure_event(window, ConfigureNotify);
}

static void register_window(struct x11_window *window, struct x11_window *parent)
{
    struct x12_x11 *server = window->owner->server;
    window->view.raise = raise_window;
    wl_list_init(&window->children);
    wl_list_insert(server->windows.prev, &window->link);
    attach_window(window, parent);
    server->window_count++;
}

static void clip_owner_changed(struct x12_x11 *, struct x11_selection *);
static void clip_disconnect(struct x12_x11 *, struct x11_client *, uint32_t);

static void destroy_window_tree(struct x11_window *window, bool notify_unmap)
{
    clip_disconnect(window->owner->server, NULL, window->id);
    struct x12_x11 *server = window->owner->server;
    struct x11_client *rc;
    wl_list_for_each(rc, &server->clients, link)
        render_cleanup(rc, window->id);
    if (server->export_focus == window->id) x12_x11_export_focus(server, 0);
    if (server->export_hover == window->id) server->export_hover = 0;
    if (window->wayland) {
        struct x12_window *wayland = window->wayland;
        x12_window_hide(wayland);
        wayland->x11_proxy = NULL;
        wlr_scene_node_reparent(&wayland->tree->node, wayland->server->windows);
        window->wayland = NULL;
    }
    for (size_t i = 0; i < X11_MAX_KEY_GRABS; ++i) {
        if (window->owner->server->key_grabs[i].window == window->id)
            window->owner->server->key_grabs[i] = (struct x11_key_grab){0};
    }
    release_pointer_grab(window);
    hide_window(window);
    if (notify_unmap && window->mapped)
        structure_event(window, UnmapNotify);
    window->mapped = false;
    x12_x11_constrain_pointer(server->compositor);
    for (size_t i = 0; i < 64; ++i) {
        struct x11_selection *selection = &window->owner->server->selections[i];
        if (selection->owner == window) {
            selection->owner = NULL;
            selection->client = NULL;
            clip_owner_changed(server, selection);
        }
    }
    while (!wl_list_empty(&window->children)) {
        struct x11_window *child = wl_container_of(window->children.prev, child, sibling);
        destroy_window_tree(child, false);
    }
    structure_event(window, DestroyNotify);
    clear_window_pixels(window);
    pixmap_unref(window->background_tile);
    wlr_scene_node_destroy(&window->view.tree->node);
    x11_properties_clear(&window->properties);
    wl_list_remove(&window->sibling);
    wl_list_remove(&window->link);
    window->owner->server->window_count--;
    free(window);
}

static void window_destroy(struct x11_window *window)
{
    destroy_window_tree(window, true);
}

static void sync_pixel_subtree(struct x11_window *window);

static void reparent_window(struct x11_window *window, struct x11_window *parent,
                            int16_t x, int16_t y);

static void restore_save_set(struct x11_client *client)
{
    struct x11_window *window;
    wl_list_for_each(window, &client->server->windows, link) {
        if (!window->save_set[client->slot])
            continue;
        window->save_set[client->slot] = false;
        struct x11_window *parent = window->parent;
        struct x11_window *surviving = parent;
        for (; parent; parent = parent->parent) {
            if (parent->owner == client)
                surviving = parent->parent;
        }
        if (surviving != window->parent) {
            int x, y, parent_x = 0, parent_y = 0;
            window_origin(window, &x, &y);
            if (surviving)
                window_origin(surviving, &parent_x, &parent_y);
            reparent_window(window, surviving, x - parent_x, y - parent_y);
            if (!window->mapped) {
                window->mapped = true;
                wlr_scene_node_set_enabled(&window->view.tree->node, true);
                structure_event(window, MapNotify);
            }
        }
    }
}

static void pixmap_unref(struct x11_pixmap *pixmap)
{
    if (!pixmap || --pixmap->references)
        return;
    pixmap->server->backing_pixels -= (size_t)pixmap->width * pixmap->height;
    pixmap->server->pixmap_count--;
    if (pixmap->dma_fd >= 0) close(pixmap->dma_fd);
    x12_pixels_unref(pixmap->pixels);
    free(pixmap);
}

static void pixmap_release_id(struct x11_pixmap *pixmap)
{
    wl_list_remove(&pixmap->link);
    pixmap_unref(pixmap);
}

/* X11 rubber bands draw on the root with IncludeInferiors. Keep the
 * underlying scene intact and make pixels transparent again on XOR erase. */
static bool outline_input(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
    (void)buffer;
    (void)sx;
    (void)sy;
    return false;
}

static void clear_outline(struct x12_x11 *server)
{
    if (server->outline.node)
        wlr_scene_node_destroy(&server->outline.node->node);
    if (server->outline.pixels)
        x12_pixels_unref(server->outline.pixels);
    free(server->outline.base);
    memset(&server->outline, 0, sizeof(server->outline));
}

static bool begin_outline(struct x11_client *client)
{
    struct x12_x11 *server = client->server;
    struct x11_outline *o = &server->outline;
    if (!o->base) {
        struct wlr_box area = {0, 0, server->width, server->height};
        o->base = x12_output_capture(server->compositor, area);
        if (!o->base)
            return false;
        o->node = wlr_scene_buffer_create(&server->compositor->scene->tree, NULL);
        if (!o->node)
            goto fail;
        o->node->point_accepts_input = outline_input;
        o->owner = client;
    }
    if (o->pending)
        return true;
    struct x12_pixels *pixels = x12_pixels_create(server->width, server->height);
    if (!pixels)
        goto fail;
    pixels->format = DRM_FORMAT_ARGB8888;
    size_t bytes = (size_t)server->width * server->height * sizeof(uint32_t);
    if (o->pixels) {
        memcpy(pixels->data, o->pixels->data, bytes);
        x12_pixels_unref(o->pixels);
    } else {
        memset(pixels->data, 0, bytes);
    }
    o->pixels = pixels;
    o->pending = true;
    struct x12_monitor *entry;
    wl_list_for_each(entry, &server->compositor->layout.outputs, link)
        x12_output_schedule_frame(entry->output);
    return true;
fail:
    clear_outline(server);
    return false;
}

static void client_destroy(struct x11_client *client);
static void sync_client_destroy(struct x11_client *client);

static bool client_requests_allowed(const struct x11_client *client)
{
    return !client->sync_wait_count && !client->presentation.source &&
        (!client->server->server_grab_owner || client->server->server_grab_owner == client);
}

static void update_client_interest(struct x11_client *client)
{
    uint32_t mask = client->output_sent < client->output_size ? WL_EVENT_WRITABLE :
        client_requests_allowed(client) ? WL_EVENT_READABLE : 0;
    if (client->source && mask != client->interest &&
        wl_event_source_fd_update(client->source, mask) == 0)
        client->interest = mask;
}

static void set_server_grab(struct x12_x11 *server, struct x11_client *owner)
{
    server->server_grab_owner = owner;
    struct x11_client *client, *next;
    wl_list_for_each_safe(client, next, &server->clients, link) {
        if (!owner && !client->source && !client->closing)
            client_destroy(client);
        else
            update_client_interest(client);
    }
}

/* Release oversized GetImage storage once the socket has drained. */
static void reset_output(struct x11_client *client)
{
    if (!wl_list_empty(&client->event_link)) {
        wl_list_remove(&client->event_link);
        wl_list_init(&client->event_link);
    }
    if (client->output && client->output != client->initial_output) {
        client->server->reply_bytes -= client->output_capacity;
        free(client->output);
    }
    client->output = client->initial_output;
    client->output_capacity = sizeof(client->initial_output);
    client->output_sent = client->output_size = 0;
}

static void release_client_buttons(struct x11_window *window, struct x11_client *client)
{
    for (size_t i = 0; i < 32; ++i) {
        if (window->grabs[i].client == client)
            window->grabs[i].client = NULL;
    }
    if (window->active_grab.client == client)
        release_pointer_grab(window);
}

static void discard_incoming(struct x11_client *client)
{
    if (!client->incoming) return;
    struct wlr_buffer *buffer = &client->incoming->buffer;
    client->server->backing_pixels -= (size_t)buffer->width * buffer->height;
    x12_pixels_unref(client->incoming);
    client->incoming = NULL;
}

static void client_destroy(struct x11_client *client)
{
    client->closing = true;
    cancel_presentation(client);
    clip_disconnect(client->server, client, 0);
    if (client->server->outline.owner == client)
        clear_outline(client->server);
    render_cleanup(client, 0);
    sync_client_destroy(client);
    if (client->server->server_grab_owner == client)
        set_server_grab(client->server, NULL);
    if (client->server->root_grab_window)
        release_client_buttons(client->server->root_grab_window, client);
    if (client->server->keyboard_grab_owner == client)
        release_keyboard_grab(client->server);
    for (size_t i = 0; i < X11_MAX_KEY_GRABS; ++i) {
        if (client->server->key_grabs[i].client == client)
            client->server->key_grabs[i] = (struct x11_key_grab){0};
    }
    for (size_t i = 0; i < 64; ++i) {
        struct x11_selection *selection = &client->server->selections[i];
        if (selection->client == client) {
            selection->owner = NULL;
            selection->client = NULL;
            clip_owner_changed(client->server, selection);
        }
    }
    bool was_wm = client->root_events & SubstructureRedirectMask;
    client->root_events = 0;
    if (was_wm)
        x12_wayland_set_window_manager(client->server->compositor, false);
    struct x11_window *window;
    wl_list_for_each(window, &client->server->windows, link) {
        window->events[client->slot] = 0;
        memset(window->xi_masks[client->slot], 0, sizeof(window->xi_masks[client->slot]));
        release_client_buttons(window, client);
    }
    restore_save_set(client);
    bool found;
    do {
        found = false;
        wl_list_for_each(window, &client->server->windows, link) {
            if (window->owner == client) {
                window_destroy(window);
                found = true;
                break;
            }
        }
    } while (found);

    for (size_t i = 0; i < X11_MAX_GCS; ++i) {
        pixmap_unref(client->graphics_contexts[i].stipple);
        pixmap_unref(client->graphics_contexts[i].tile);
        pixmap_unref(client->graphics_contexts[i].clip_mask);
    }
    /* Keep retained pixmap IDs addressable after the producer exits.
     * Reserve its resource base until the group is explicitly released. */
    bool retained = false;
    struct x11_pixmap *pixmap, *next;
    wl_list_for_each_safe(pixmap, next, &client->server->pixmaps, link) {
        if (pixmap->owner != client) continue;
        pixmap->owner = NULL;
        if (client->close_down_mode == DestroyAll) {
            pixmap_release_id(pixmap);
        } else {
            pixmap->retained = client->close_down_mode;
            retained = true;
        }
    }

    for (unsigned i = 0; i < X11_MAX_SEGMENTS; ++i)
        if (client->segments[i].id)
            shmdt(client->segments[i].data);
    client->server->slots[client->slot] = retained;
    client->server->client_count--;
    wl_list_remove(&client->link);
    if (client->source)
        wl_event_source_remove(client->source);
    close(client->fd);
    if (client->received_fd >= 0) close(client->received_fd);
    if (client->reply_fd >= 0) close(client->reply_fd);
    reset_output(client);
    free(client->cursors);
    discard_incoming(client);
    client->server->input_bytes -= client->input_capacity;
    free(client->input);
    free(client);
}

static void setup_reply(struct x11_client *client)
{
    /* Success prefix, server descriptor, vendor, format, screen, depth, visual. */
    uint8_t *out = client->output;
    client->output_size = 8 + 36 + 4 * 8 + 40 + 4 * 8 + 2 * 24;
    memset(out, 0, client->output_size);
    out[0] = 1;
    put16(client, out + 2, 11);
    put16(client, out + 6, (client->output_size - 8) / 4);

    uint8_t *setup = out + 8;
    put32(client, setup, 1);
    put32(client, setup + 4, (client->slot + 1) << 20);
    put32(client, setup + 8, X11_ID_MASK);
    put16(client, setup + 16, 3);
    put16(client, setup + 18, X11_MAX_REQUEST / 4);
    setup[20] = 1;
    setup[21] = 4;
    setup[24] = 32;
    setup[25] = 32;
    setup[26] = X11_MIN_KEYCODE;
    setup[27] = X11_MAX_KEYCODE;
    memcpy(setup + 32, "X12", 3);

    uint8_t *format = setup + 36;
    format[0] = 1;
    format[1] = 1;
    format[2] = 32;
    format[8] = 24;
    format[9] = 32;
    format[10] = 32;

    format[16] = format[17] = 8;
    format[18] = 32;
    format[24] = format[25] = format[26] = 32;

    uint8_t *screen = format + 32;
    put32(client, screen, X11_ROOT);
    put32(client, screen + 4, X11_COLORMAP);
    put32(client, screen + 8, 0xffffff);
    put16(client, screen + 20, client->server->width);
    put16(client, screen + 22, client->server->height);
    put16(client, screen + 24, client->server->mm_width);
    put16(client, screen + 26, client->server->mm_height);
    put16(client, screen + 28, 1);
    put16(client, screen + 30, 1);
    put32(client, screen + 32, X11_VISUAL);
    screen[38] = 24;
    screen[39] = 4;
    screen[48] = 8;
    screen[56] = 32;
    screen[40] = 1;

    uint8_t *depth = screen + 64;
    depth[0] = 24;
    put16(client, depth + 2, 2);
    uint8_t *visual = depth + 8;
    put32(client, visual, X11_VISUAL);
    visual[4] = TrueColor;
    visual[5] = 8;
    put16(client, visual + 6, 256);
    put32(client, visual + 8, 0xff0000);
    put32(client, visual + 12, 0x00ff00);
    put32(client, visual + 16, 0x0000ff);
    memcpy(visual + 24, visual, 24);
    put32(client, visual + 24, X11_SINGLE_VISUAL);
}

static void setup_failure(struct x11_client *client)
{
    static const char reason[] = "X12 requires X11 version 11.0";
    uint8_t *out = client->output;
    client->output_size = 8 + padded(sizeof(reason) - 1);
    memset(out, 0, client->output_size);
    out[1] = sizeof(reason) - 1;
    put16(client, out + 2, 11);
    put16(client, out + 6, (client->output_size - 8) / 4);
    memcpy(out + 8, reason, sizeof(reason) - 1);
    client->closing = true;
}

static uint8_t *packet(struct x11_client *client, uint8_t type)
{
    uint8_t *out = client->output;
    client->output_size = 32;
    memset(out, 0, client->output_size);
    out[0] = type;
    put16(client, out + 2, client->sequence);
    return out;
}

static void request_error(struct x11_client *client, uint8_t opcode,
                          uint8_t error, uint32_t value)
{
    wlr_log(WLR_DEBUG, "X11 opcode=%u error=%u value=0x%x sequence=%u",
            opcode, error, value, client->sequence);
    uint8_t *out = packet(client, 0);
    out[1] = error;
    put32(client, out + 4, value);
    out[10] = opcode;
}

static struct x11_window *find_window(struct x12_x11 *server, uint32_t id)
{
    struct x11_window *window;
    wl_list_for_each(window, &server->windows, link) {
        if (window->id == id)
            return window;
    }
    return NULL;
}

static struct x11_gc *find_gc(struct x11_client *client, uint32_t id)
{
    for (size_t i = 0; id && i < X11_MAX_GCS; ++i) {
        if (client->graphics_contexts[i].id == id)
            return &client->graphics_contexts[i];
    }
    return NULL;
}

static struct x11_font_resource *find_font_id(struct x11_client *client, uint32_t id)
{
    for (size_t i = 0; id && i < X11_MAX_FONTS; ++i) {
        if (client->fonts[i].id == id)
            return &client->fonts[i];
    }
    return NULL;
}

static struct x11_cursor_resource *find_cursor(struct x12_x11 *server, uint32_t id)
{
    if (!id)
        return NULL;
    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link) {
        if (id >> 20 != client->slot + 1)
            continue;
        for (size_t i = 0; i < client->cursor_capacity; ++i) {
            if (client->cursors[i].id == id)
                return &client->cursors[i];
        }
    }
    return NULL;
}

static struct x11_pixmap *find_pixmap(struct x12_x11 *server, uint32_t id)
{
    struct x11_pixmap *pixmap;
    wl_list_for_each(pixmap, &server->pixmaps, link) {
        if (pixmap->id == id)
            return pixmap;
    }
    return NULL;
}

static struct x11_sync_counter *sync_find_counter(struct x12_x11 *server, uint32_t id)
{
    for (size_t i = 0; id && i < X11_MAX_SYNC_OBJECTS; ++i) {
        if (server->sync_counters[i].id == id)
            return &server->sync_counters[i];
    }
    return NULL;
}

static struct x11_sync_alarm *sync_find_alarm(struct x12_x11 *server, uint32_t id)
{
    for (size_t i = 0; id && i < X11_MAX_SYNC_OBJECTS; ++i) {
        if (server->sync_alarms[i].id == id)
            return &server->sync_alarms[i];
    }
    return NULL;
}

static struct x11_sync_fence *sync_find_fence(struct x12_x11 *server, uint32_t id)
{
    for (size_t i = 0; id && i < X11_MAX_SYNC_OBJECTS; ++i) {
        if (server->sync_fences[i].id == id)
            return &server->sync_fences[i];
    }
    return NULL;
}

static uint32_t *find_colormap(struct x12_x11 *server, uint32_t id)
{
    struct x11_client *owner;
    wl_list_for_each(owner, &server->clients, link) {
        for (size_t i = 0; i < 32; ++i)
            if (id && owner->colormaps[i] == id)
                return &owner->colormaps[i];
    }
    return NULL;
}

static bool valid_colormap(struct x12_x11 *server, uint32_t id)
{
    return id == X11_COLORMAP || find_colormap(server, id);
}

static struct glx_resource *glx_find(struct x11_client *client, uint32_t id)
{
    for (size_t i = 0; i < sizeof(client->glx) / sizeof(client->glx[0]); i++)
        if (client->glx[i].id == id)
            return &client->glx[i];
    return NULL;
}

static struct present_subscription *present_find(struct x11_client *client, uint32_t id)
{
    for (size_t i = 0; i < sizeof(client->present) / sizeof(client->present[0]); i++)
        if (client->present[i].id == id)
            return &client->present[i];
    return NULL;
}

static struct x11_segment *find_segment(struct x11_client *client, uint32_t id)
{
    for (unsigned i = 0; i < X11_MAX_SEGMENTS; ++i)
        if (client->segments[i].id == id)
            return &client->segments[i];
    return NULL;
}

static bool resource_id_available(struct x11_client *client, uint32_t id)
{
    return (id & ~(uint32_t)X11_ID_MASK) == (client->slot + 1) << 20 &&
        !find_window(client->server, id) && !find_gc(client, id) && !find_font_id(client, id) &&
        !find_cursor(client->server, id) && !find_colormap(client->server, id) && !find_pixmap(client->server, id) &&
        !sync_find_counter(client->server, id) && !sync_find_alarm(client->server, id) &&
        !sync_find_fence(client->server, id) && !glx_find(client, id) &&
        !present_find(client, id) && !find_segment(client, id) && !render_find(client, id);
}

static uint32_t drawable_mask(unsigned depth)
{
    return UINT32_MAX >> (32 - depth);
}

static uint8_t *queue_sized_event(struct x11_client *client, uint8_t type, size_t size)
{
    if (client->closing || !client->source)
        return NULL;
    if (client->output_capacity - client->output_size < size && client->output_sent) {
        size_t pending = client->output_size - client->output_sent;
        memmove(client->output, client->output + client->output_sent, pending);
        client->output_size = pending;
        client->output_sent = 0;
    }
    if (client->output_capacity - client->output_size < size) {
        if (type != MotionNotify)
            client->closing = true;
        return NULL;
    }
    uint8_t *out = client->output + client->output_size;
    client->output_size += size;
    memset(out, 0, size);
    out[0] = type;
    put16(client, out + 2, client->sequence);
    if (wl_list_empty(&client->event_link)) {
        wl_list_insert(&client->server->event_clients, &client->event_link);
        update_client_interest(client);
    }
    return out;
}

static uint8_t *queue_event(struct x11_client *client, uint8_t type)
{
    return queue_sized_event(client, type, 32);
}

static uint32_t xi_mask(struct x11_window *window, struct x11_client *client, unsigned device)
{
    const uint32_t *masks = window->id == X11_ROOT ? client->xi_masks :
        window->xi_masks[client->slot];
    return masks[XIAllDevices] | masks[XIAllMasterDevices] | masks[device] | masks[device + 2];
}

static bool xi_selected(struct x11_window *window, unsigned type)
{
    struct x11_client *client;
    wl_list_for_each(client, &window->owner->server->clients, link) {
        if (xi_mask(window, client, 2) & (1u << type))
            return true;
    }
    return false;
}

static uint32_t xi_coord(double value)
{
    return (uint32_t)(int64_t)(value * 65536.0);
}

/* XI2 uses the core event numbers for keys, buttons, motion and crossing. */
static void xi_device_event(struct x11_window *window, struct x11_client *client,
                            unsigned type, unsigned detail, uint32_t time, uint32_t child,
                            double x, double y, uint16_t state, unsigned device, unsigned source,
                            bool repeat)
{
    bool crossing = type >= XI_Enter;
    size_t bytes = crossing ? 76 : 84;
    uint8_t *out = queue_sized_event(client, GenericEvent, bytes);
    if (!out)
        return;
    int ox = 0, oy = 0;
    if (window->id != X11_ROOT)
        window_origin(window, &ox, &oy);
    out[1] = X11_XINPUT;
    put32(client, out + 4, (bytes - 32) / 4);
    put16(client, out + 8, type);
    put16(client, out + 10, device);
    put32(client, out + 12, time);
    put32(client, out + 20, X11_ROOT);
    put32(client, out + 24, window->id);
    put32(client, out + 28, child);
    put32(client, out + 32, xi_coord(x));
    put32(client, out + 36, xi_coord(y));
    put32(client, out + 40, xi_coord(x - ox));
    put32(client, out + 44, xi_coord(y - oy));
    if (crossing) {
        put16(client, out + 16, source);
        out[19] = detail;
        out[48] = 1;
        out[49] = window->view.server->focused == &window->view;
        put16(client, out + 50, 1);
    } else {
        put32(client, out + 16, detail);
        put16(client, out + 48, 1);
        put16(client, out + 52, source);
        if (repeat && type == XI_KeyPress)
            put32(client, out + 56, XIKeyRepeat);
    }
    uint8_t *mods = out + (crossing ? 52 : 60);
    put32(client, mods, state & 255);
    put32(client, mods + 12, state & 255);
    mods[18] = mods[19] = client->server->xkb_state[4];
    out[bytes - 4] = (state >> 7) & 0x3e;
}

static bool xi_event(struct x11_window *window, struct x11_client *client,
                     unsigned type, unsigned detail, uint32_t time, uint32_t child,
                     double x, double y, uint16_t state, uint32_t grab_mask, bool repeat)
{
    unsigned master = type == XI_KeyPress || type == XI_KeyRelease || type >= XI_FocusIn ? 3 : 2;
    unsigned source = master + 2;
    const uint32_t *masks = window->id == X11_ROOT ? client->xi_masks :
        window->xi_masks[client->slot];
    uint32_t bit = 1u << type;
    /* A physical device produces its own event before the paired master.
     * Grabbing the master does not turn a source event into a master event. */
    if (type <= XI_Motion && ((masks[XIAllDevices] | masks[source]) & bit))
        xi_device_event(window, client, type, detail, time, child, x, y, state, source, source, repeat);
    if (!((masks[XIAllDevices] | masks[XIAllMasterDevices] | masks[master] | grab_mask) & bit))
        return false;
    xi_device_event(window, client, type, detail, time, child, x, y, state, master, source, repeat);
    return true;
}

static void window_activate(struct x12_window *view, bool active)
{
    struct x11_window *window = wl_container_of(view, window, view);
    struct x12_x11 *server = window->owner->server;
    /* A reparenting WM also observes focus on the ancestors of its client. */
    for (struct x11_window *target = window; target; target = target->parent) {
        struct x11_client *client;
        wl_list_for_each(client, &server->clients, link) {
            xi_event(target, client, active ? XI_FocusIn : XI_FocusOut,
                     target == window ? NotifyNonlinear : NotifyNonlinearVirtual,
                     monotonic_ms(), None, view->server->cursor.x, view->server->cursor.y, 0, 0, false);
            if (!(target->events[client->slot] & FocusChangeMask))
                continue;
            uint8_t *out = queue_event(client, active ? FocusIn : FocusOut);
            if (out) {
                out[1] = target == window ? NotifyNonlinear : NotifyNonlinearVirtual;
                put32(client, out + 4, target->id);
                out[8] = NotifyNormal;
            }
        }
    }
}

static uint8_t x11_button(uint32_t code)
{
    switch (code) {
    case BTN_LEFT: return 1;
    case BTN_MIDDLE: return 2;
    case BTN_RIGHT: return 3;
    case BTN_SIDE: return 8;
    case BTN_EXTRA: return 9;
    default: return 0;
    }
}

static int16_t event_coordinate(double value)
{
    if (value < INT16_MIN)
        return INT16_MIN;
    if (value > INT16_MAX)
        return INT16_MAX;
    return (int16_t)value;
}

static uint16_t core_modifiers(struct x12_x11 *server, xkb_mod_mask_t modifiers)
{
    static const char *const names[X11_MODIFIER_COUNT] = {
        "Shift", "Lock", "Control", "Mod1", "Mod2", "Mod3", "Mod4", "Mod5",
    };
    struct wlr_keyboard *keyboard = server->compositor->seat->keyboard_state.keyboard;
    if (keyboard && keyboard->keymap) return x12_modifier_mask(keyboard, modifiers);
    struct xkb_keymap *keymap = server->default_keymap;
    uint16_t state = 0;
    for (unsigned i = 0; i < X11_MODIFIER_COUNT; ++i) {
        xkb_mod_index_t index = xkb_keymap_mod_get_index(keymap, names[i]);
        if (index != XKB_MOD_INVALID && index < 32 && (modifiers & (1u << index)))
            state |= 1u << i;
    }
    return state;
}

void x12_x11_modifiers(struct x12_x11 *server, const struct wlr_keyboard_modifiers *state)
{
    if (!server)
        return;
    uint8_t next[] = {0, core_modifiers(server, state->depressed),
        core_modifiers(server, state->latched), core_modifiers(server, state->locked), state->group};
    next[0] = next[1] | next[2] | next[3];
    uint16_t changed = 0;
    for (unsigned i = 0; i < sizeof(next); ++i)
        if (server->xkb_state[i] != next[i])
            changed |= 1u << i;
    if (changed & XkbGroupStateMask)
        changed |= XkbGroupLockMask;
    if (changed & XkbModifierStateMask)
        changed |= XkbCompatStateMask | XkbGrabModsMask | XkbCompatGrabModsMask |
            XkbLookupModsMask | XkbCompatLookupModsMask;
    memcpy(server->xkb_state, next, sizeof(next));
    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link) {
        if (!(changed & client->xkb_state_events))
            continue;
        uint8_t *out = queue_event(client, X11_XKB_EVENT);
        if (!out)
            continue;
        out[1] = XkbStateNotify;
        put32(client, out + 4, monotonic_ms());
        out[8] = 3;
        memcpy(out + 9, next, sizeof(next));
        out[18] = next[4];
        memset(out + 19, next[0], 5);
        put16(client, out + 26, changed);
    }
}

static void clear_frozen_pointer_events(struct x12_x11 *server)
{
    struct x11_pointer_event *pending, *next;
    wl_list_for_each_safe(pending, next, &server->frozen_pointer_events, link) {
        wl_list_remove(&pending->link);
        free(pending);
    }
    server->frozen_pointer_count = 0;
}

static void release_pointer_grab(struct x11_window *window)
{
    struct x12_x11 *x11 = window->owner->server;
    struct x12_server *server = window->view.server;
    if (x11->sync_pointer_grab == window) {
        x11->sync_pointer_grab = NULL;
        x11->sync_pointer_owner = NULL;
        x11->keyboard_pointer_freeze = false;
        x11->pointer_frozen = false;
        x11->pointer_freeze_on_button = false;
        clear_frozen_pointer_events(x11);
    }
    if (x11->export_pointer_grab == window) {
        x11->export_pointer_grab = NULL;
        x12_export_schedule(x11->export);
    }
    window->drag_target = None;
    window->active_grab = (struct x11_button_grab){0};
    window->view.explicit_pointer_grab = false;
    window->view.grab_cursor_name = NULL;
    if (server->pointer_grab == &window->view &&
        (window->id == X11_ROOT || !server->pointer_grab_buttons))
        server->pointer_grab = NULL;
}

static bool confinement_box(struct x12_x11 *server, uint32_t id, struct wlr_box *box)
{
    *box = (struct wlr_box){0, 0, server->width, server->height};
    if (id == X11_ROOT)
        return true;
    struct x11_window *window = find_window(server, id);
    if (!window)
        return false;
    for (; window; window = window->parent) {
        struct wlr_box bounds = {.width = window->width, .height = window->height};
        struct wlr_box clip;
        if (!window_origin(window, &bounds.x, &bounds.y) ||
            !x12_box_intersection(&clip, box, &bounds))
            return false;
        *box = clip;
    }
    return true;
}

void x12_x11_constrain_pointer(struct x12_server *server)
{
    if (!server->pointer_grab)
        return;
    struct x11_window *grab = wl_container_of(server->pointer_grab, grab, view);
    if (!grab->active_grab.confine)
        return;
    struct wlr_box box;
    if (!confinement_box(grab->owner->server, grab->active_grab.confine, &box)) {
        release_pointer_grab(grab);
        server->pointer_grab = NULL;
        return;
    }
    struct x12_cursor *cursor = &server->cursor;
    double x = cursor->x, y = cursor->y;
    if (x < box.x) x = box.x;
    if (y < box.y) y = box.y;
    if (x >= box.x + box.width) x = box.x + box.width - 1;
    if (y >= box.y + box.height) y = box.y + box.height - 1;
    if (x != cursor->x || y != cursor->y)
        x12_cursor_warp(server, x, y);
}

void x12_x11_reset_grabs(struct x12_x11 *server)
{
    if (!server)
        return;
    release_keyboard_grab(server);
    if (server->export_pointer_grab)
        release_pointer_grab(server->export_pointer_grab);
    if (server->compositor->pointer_grab) {
        struct x11_window *window =
            wl_container_of(server->compositor->pointer_grab, window, view);
        release_pointer_grab(window);
    }
    x12_export_reset_input(server->export);
}

static bool activate_key_grab(struct x11_window *window, uint8_t keycode, uint16_t state)
{
    struct x12_x11 *server = window->owner->server;
    if (server->keyboard_grab_owner)
        return false;
    for (size_t i = 0; i < X11_MAX_KEY_GRABS; ++i) {
        struct x11_key_grab *grab = &server->key_grabs[i];
        if (!grab->client ||
            (grab->keycode && grab->keycode != keycode) ||
            (grab->modifiers != AnyModifier && grab->modifiers != (state & 0xff)) ||
            (grab->window != X11_ROOT &&
             !window_descends_from(window, find_window(server, grab->window))))
            continue;
        server->keyboard_grab_owner = grab->client;
        server->keyboard_grab_window = grab->window;
        server->keyboard_grab_keycode = keycode;
        server->xi_keyboard_events = grab->xi_events;
        server->keyboard_passive_grab = true;
        server->compositor->keyboard_grab = &window->view;
        return true;
    }
    return false;
}

static void window_input(struct x12_window *view, const struct x12_input_event *event);

/* Resolve the topmost surface once across native and bridged windows.
 * Propagation from this point follows X11 ancestry alone. */
static struct x11_window *window_at_point(struct x12_server *server, double x, double y)
{
    double sx, sy;
    struct wlr_scene_node *node = x12_scene_hit(&server->scene->tree.node, server->drag_icon, x, y, &sx, &sy);
    for (struct wlr_scene_tree *tree = node ? node->parent : NULL; tree; tree = tree->node.parent) {
        struct x12_window *view = tree->node.data;
        if (view && view->input == window_input) {
            struct x11_window *window = wl_container_of(view, window, view);
            return window;
        }
    }
    return NULL;
}

static uint32_t child_under(struct x11_window *parent, struct x11_window *hit)
{
    if (parent && parent->id == X11_ROOT) parent = NULL;
    for (; hit; hit = hit->parent)
        if (hit->parent == parent) return hit->id;
    return None;
}


static void request_managed_geometry(struct x11_window *window, uint16_t mask,
                                     int16_t x, int16_t y, uint16_t width, uint16_t height);

/* A separately owned renderer can have multiple children, some inset by
 * just one pixel. Hit-test their shared frame in root coordinates. */
static struct x11_window *embedded_frame(struct x11_window *window)
{
    struct x11_window *child = window;
    while (child->parent && child->parent->owner == window->owner)
        child = child->parent;
    return child->parent;
}

static unsigned frame_edges(const struct x11_window *frame, int x, int y)
{
    if (x < 0 || y < 0 || x >= frame->width || y >= frame->height)
        return 0;
    const int grip = 5;
    unsigned edges = x < grip ? WLR_EDGE_LEFT : x >= frame->width - grip ? WLR_EDGE_RIGHT : 0;
    edges |= y < grip ? WLR_EDGE_TOP : y >= frame->height - grip ? WLR_EDGE_BOTTOM : 0;
    return edges;
}

const char *x12_x11_frame_cursor(struct x12_window *view)
{
    if (view->input != window_input)
        return NULL;
    struct x11_window *window = wl_container_of(view, window, view);
    unsigned edges = window->drag_edges;
    if (!window->drag_target) {
        struct x11_window *frame = embedded_frame(window);
        int left, top;
        if (view->server->pointer_grab || !frame || !frame->client_frame ||
            !window_origin(frame, &left, &top))
            return NULL;
        edges = frame_edges(frame, view->server->cursor.x - left, view->server->cursor.y - top);
    }
    return x12_resize_cursor(edges);
}

static void resize_frame(struct x11_window *window, struct x11_window *frame, int dx, int dy)
{
    struct wlr_box box = window->drag_start;
    unsigned edges = window->drag_edges;
    uint16_t mask = 0;
    int min_width, min_height;
    x12_x11_export_min_size(window->owner->server, frame->id, &min_width, &min_height);
    if (edges & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) {
        int width = box.width + (edges & WLR_EDGE_LEFT ? -dx : dx);
        if (width < min_width) width = min_width;
        if (width < 1) width = 1;
        if (width > UINT16_MAX) width = UINT16_MAX;
        if (edges & WLR_EDGE_LEFT) {
            box.x += box.width - width;
            mask |= CWX;
        }
        box.width = width;
        mask |= CWWidth;
    }
    if (edges & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) {
        int height = box.height + (edges & WLR_EDGE_TOP ? -dy : dy);
        if (height < min_height) height = min_height;
        if (height < 1) height = 1;
        if (height > UINT16_MAX) height = UINT16_MAX;
        if (edges & WLR_EDGE_TOP) {
            box.y += box.height - height;
            mask |= CWY;
        }
        box.height = height;
        mask |= CWHeight;
    }
    request_managed_geometry(frame, mask, event_coordinate(box.x), event_coordinate(box.y),
                             box.width, box.height);
}

static bool embedded_frame_drag(struct x11_window *window, uint8_t type,
                                uint8_t detail, int x, int y)
{
    if (type == ButtonPress && detail == 1) {
        if (window->active_grab.client || window->view.explicit_pointer_grab)
            return false;
        window->drag_target = None;
        struct x11_window *frame = embedded_frame(window);
        if (!frame || !frame->client_frame)
            return false;
        int left, top;
        if (!window_origin(frame, &left, &top))
            return false;
        int dx = x - left, dy = y - top;
        window->drag_edges = frame_edges(frame, dx, dy);
        if (!window->drag_edges && (dy < 0 || dy >= 30 || dx < frame->width / 3 ||
            dx >= 2 * frame->width / 3 || window->width != frame->width ||
            window->height != frame->height))
            return false;
        window->drag_target = frame->id;
        window->drag_start = (struct wlr_box){left, top, frame->width, frame->height};
        window->drag_root_x = x;
        window->drag_root_y = y;
        window->dragging = false;
        /* The implicit pointer grab owns an edge gesture until release.
         * Sending it to the renderer as well can activate a corner button. */
        return window->drag_edges != 0;
    } else if (type == ButtonRelease && detail == 1) {
        bool resizing = window->drag_target && window->drag_edges;
        window->drag_target = None;
        return resizing;
    } else if (type == MotionNotify && window->drag_target) {
        struct x11_window *frame = embedded_frame(window);
        if (!frame || frame->id != window->drag_target || !frame->client_frame ||
            !(window->view.server->pointer_grab_buttons & 1))
            return false;
        /* Always use the press geometry, even while the renderer catches
         * up with ConfigureNotify from the previous motion. */
        int dx = x - window->drag_root_x, dy = y - window->drag_root_y;
        if (window->drag_edges) {
            resize_frame(window, frame, dx, dy);
            return true;
        }
        if (!window->view.explicit_pointer_grab)
            return false;
        if (!window->dragging && abs(dx) < 6 && abs(dy) < 6)
            return false;
        window->dragging = true;
        request_managed_geometry(frame, CWX | CWY, event_coordinate(window->drag_start.x + dx),
            event_coordinate(window->drag_start.y + dy), frame->width, frame->height);
    }
    return false;
}

static void dispatch_window_input(struct x12_window *view, const struct x12_input_event *event,
                                  bool saved)
{
    struct x11_window *window = wl_container_of(view, window, view);
    bool snapshot = saved || event->forwarded;
    double pointer_x = snapshot ? event->root_x : view->server->cursor.x;
    double pointer_y = snapshot ? event->root_y : view->server->cursor.y;
    unsigned buttons = snapshot ? event->buttons : view->server->pointer_grab_buttons;
    uint16_t state = core_modifiers(window->owner->server, event->modifiers);
    for (unsigned code = BTN_LEFT; code <= BTN_MIDDLE; ++code) {
        uint8_t button = x11_button(code);
        if (button && (buttons & (1u << (code - BTN_LEFT))))
            state |= Button1Mask << (button - 1);
    }

    uint8_t type, detail = 0;
    uint32_t mask;
    switch (event->kind) {
    case X12_KEYBOARD_KEY:
        if (event->code > 247)
            return;
        type = event->pressed ? KeyPress : KeyRelease;
        mask = event->pressed ? KeyPressMask : KeyReleaseMask;
        detail = event->code + 8;
        break;
    case X12_POINTER_BUTTON:
        detail = x11_button(event->code);
        if (!detail)
            return;
        type = event->pressed ? ButtonPress : ButtonRelease;
        mask = event->pressed ? ButtonPressMask : ButtonReleaseMask;
        if (detail <= 3)
            state ^= Button1Mask << (detail - 1);
        break;
    case X12_POINTER_SCROLL:
        detail = event->code;
        type = event->pressed ? ButtonPress : ButtonRelease;
        mask = event->pressed ? ButtonPressMask : ButtonReleaseMask;
        if (!event->pressed && detail <= 5)
            state |= Button1Mask << (detail - 1);
        break;
    case X12_POINTER_ENTER:
    case X12_POINTER_LEAVE:
        type = event->kind == X12_POINTER_ENTER ? EnterNotify : LeaveNotify;
        mask = type == EnterNotify ? EnterWindowMask : LeaveWindowMask;
        detail = event->forwarded ? NotifyNonlinear : event->crossing_detail;
        break;
    case X12_POINTER_MOTION:
        type = MotionNotify;
        mask = PointerMotionMask;
        if (buttons)
            mask |= ButtonMotionMask;
        if (state & Button1Mask)
            mask |= Button1MotionMask;
        if (state & Button2Mask)
            mask |= Button2MotionMask;
        if (state & Button3Mask)
            mask |= Button3MotionMask;
        break;
    default:
        return;
    }
    if (!event->forwarded && (type == ButtonPress || type == ButtonRelease || type == MotionNotify) &&
        embedded_frame_drag(window, type, detail, event_coordinate(pointer_x), event_coordinate(pointer_y)))
        return;
    if (!saved && type == ButtonPress && !window->active_grab.client) {
        for (size_t i = 0; i < 32; ++i) {
            const struct x11_button_grab *grab = &window->grabs[i];
            if (grab->client && (!grab->button || grab->button == detail) &&
                (grab->modifiers == AnyModifier || grab->modifiers == (state & 255))) {
                struct wlr_box box;
                if (grab->confine && !confinement_box(window->owner->server, grab->confine, &box))
                    continue;
                window->active_grab = *grab;
                x12_x11_constrain_pointer(view->server);
                if (grab->synchronous) {
                    struct x12_x11 *server = window->owner->server;
                    server->sync_pointer_grab = window;
                    server->sync_pointer_owner = grab->client;
                    server->sync_pointer_time = event->time;
                    server->pointer_frozen = true;
                    server->passive_press = *event;
                    server->passive_press.root_x = pointer_x;
                    server->passive_press.root_y = pointer_y;
                    server->passive_press.buttons = buttons;
                }
                break;
            }
        }
    }
    if (event->kind == X12_KEYBOARD_KEY && event->pressed)
        activate_key_grab(window, detail, state);
    struct x11_client *crossing_owner = NULL;
    if (type == EnterNotify || type == LeaveNotify) {
        struct x11_window *export_grab = window->owner->server->export_pointer_grab;
        struct x12_window *held = event->forwarded
            ? (export_grab ? &export_grab->view : NULL) : view->server->pointer_grab;
        if (held && held->input == window_input) {
            struct x11_window *grab_window = wl_container_of(held, grab_window, view);
            struct x11_button_grab grab = grab_window->active_grab;
            if (grab.client && (!grab.owner_events ||
                (!(window->events[grab.client->slot] & mask) &&
                 !(xi_mask(window, grab.client, 2) & (1u << type)))))
                return;
            crossing_owner = grab.client;
        }
    }
    struct x11_button_grab grab = window->active_grab;
    struct x11_window *held = window->owner->server->export_pointer_grab;
    if (event->forwarded && held &&
            (type == ButtonPress || type == ButtonRelease || type == MotionNotify)) {
        if (held->active_grab.client) {
            grab = held->active_grab;
            struct x11_window *selected = window;
            if (grab.owner_events) {
                while (selected && !(selected->events[grab.client->slot] & mask) &&
                       !(xi_mask(selected, grab.client, 2) & (1u << type)))
                    selected = selected->parent;
            }
            window = grab.owner_events && selected ? selected : held;
            view = &window->view;
        }
    }
    bool root_grab = grab.client && window->id == X11_ROOT;
    if (type == ButtonRelease && !buttons && !view->explicit_pointer_grab)
        release_pointer_grab(window);
    if (event->kind == X12_KEYBOARD_KEY || type == EnterNotify || type == LeaveNotify)
        grab.client = NULL;
    struct x11_window *under_pointer = NULL;
    if (!event->forwarded && grab.client)
        under_pointer = window_at_point(view->server, pointer_x, pointer_y);
    if (grab.client && grab.owner_events) {
        for (struct x11_window *candidate = under_pointer; candidate; candidate = candidate->parent) {
            if ((candidate->events[grab.client->slot] & mask) ||
                (xi_mask(candidate, grab.client, 2) & (1u << type))) {
                window = candidate;
                view = &candidate->view;
                grab.mask = 0;
                root_grab = false;
                break;
            }
        }
    }
    struct x11_client *keyboard_owner = event->kind == X12_KEYBOARD_KEY ?
        window->owner->server->keyboard_grab_owner : NULL;
    if (!event->forwarded && event->kind == X12_KEYBOARD_KEY && !keyboard_owner) {
        struct x12_cursor *cursor = &view->server->cursor;
        struct x11_window *hit = window_at_point(view->server, cursor->x, cursor->y);
        struct x11_window *target = hit && window_descends_from(hit, window) ? hit : window;
        for (; target != window; target = target->parent) {
            bool selected = false;
            for (unsigned i = 0; i < X11_MAX_CLIENTS; ++i)
                selected |= (target->events[i] & mask) != 0;
            if (selected)
                break;
        }
        window = target;
        view = &target->view;
    }
    uint32_t event_child = type == EnterNotify || type == LeaveNotify ? event->crossing_child : None;
    /* An explicit grab redirects delivery, but the child field must still
     * identify the window under the pointer (e.g. a root menu or submenu). */
    if (grab.client && !event->forwarded)
        event_child = child_under(window, under_pointer);
    if (!grab.client && (event->kind == X12_POINTER_BUTTON ||
                         event->kind == X12_POINTER_MOTION ||
                         event->kind == X12_POINTER_SCROLL)) {
        /* Top-level windows have no scene parent window, but their X11
         * parent is still the root. A WM can track menus there after ungrab. */
        while (window->id != X11_ROOT && !(window_event_mask(window) & mask) &&
               !xi_selected(window, type)) {
            mask &= ~window->dont_propagate;
            if (!mask)
                return;
            event_child = window->id;
            window = window->parent ? window->parent : window->owner->server->root_grab_window;
        }
        view = &window->view;
    }
    struct x11_client *client;
    wl_list_for_each(client, &window->owner->server->clients, link) {
        if ((keyboard_owner && client != keyboard_owner) ||
            (crossing_owner && client != crossing_owner))
            continue;
        bool grabbed_keyboard = keyboard_owner == client;
        uint32_t selected = grabbed_keyboard ? mask :
            window->id == X11_ROOT ? client->root_events : window->events[client->slot];
        if (grab.client) {
            if (client != grab.client)
                continue;
            selected = grab.mask | (grab.owner_events ? selected : 0);
        }
        if (event->repeat && !event->pressed && (client->xkb_flags & XkbPCF_DetectableAutoRepeatMask))
            continue;
        /* Master device events supersede core events for the same recipient. */
        bool xi_delivered = xi_event(window, client, type, detail, event->time, event_child,
                 pointer_x, pointer_y, state,
                 grabbed_keyboard ? client->server->xi_keyboard_events : grab.client ? grab.xi_events : 0,
                 event->repeat);
        if (xi_delivered || !(selected & mask))
            continue;
        uint8_t *out = queue_event(client, type);
        if (!out)
            continue;
        double x = pointer_x, y = pointer_y;
        int window_x, window_y;
        window_origin(window, &window_x, &window_y);
        out[1] = detail;
        put32(client, out + 4, event->time);
        put32(client, out + 8, X11_ROOT);
        bool to_root = root_grab && client == grab.client;
        uint32_t event_window = grabbed_keyboard && window->owner->server->keyboard_grab_window ?
            window->owner->server->keyboard_grab_window : to_root ? X11_ROOT : window->id;
        if (client->server->debug && (type == ButtonPress || type == ButtonRelease))
            fprintf(stderr, "x12: button %u %s -> window %#x client %u grab=%d root=%.0f,%.0f local=%.0f,%.0f\n",
                    detail, type == ButtonPress ? "press" : "release",
                    event_window, client->slot, grab.client != NULL, x, y,
                    event_window == X11_ROOT ? x : x - window_x,
                    event_window == X11_ROOT ? y : y - window_y);
        put32(client, out + 12, event_window);
        put32(client, out + 16, event_child);
        put16(client, out + 20, (uint16_t)event_coordinate(x));
        put16(client, out + 22, (uint16_t)event_coordinate(y));
        put16(client, out + 24, (uint16_t)event_coordinate(event_window == X11_ROOT ? x : x - window_x));
        put16(client, out + 26, (uint16_t)event_coordinate(event_window == X11_ROOT ? y : y - window_y));
        put16(client, out + 28, state | XkbBuildCoreState(0, client->server->xkb_state[4]));
        if (type == EnterNotify || type == LeaveNotify) {
            out[30] = NotifyNormal;
            out[31] = ELFlagSameScreen;
            struct x12_window *focused = view->server->focused;
            if (focused && focused->input == window_input) {
                struct x11_window *focus = wl_container_of(focused, focus, view);
                if (window_descends_from(window, focus))
                    out[31] |= ELFlagFocus;
            }
        } else {
            out[30] = 1;
        }
    }
    if (event->kind == X12_KEYBOARD_KEY && !event->pressed &&
        window->owner->server->keyboard_passive_grab &&
        window->owner->server->keyboard_grab_keycode == detail)
        release_keyboard_grab(window->owner->server);
}

static bool pointer_button_event(const struct x12_input_event *event)
{
    return event->kind == X12_POINTER_BUTTON || event->kind == X12_POINTER_SCROLL;
}

void x12_x11_relative_motion(struct x12_x11 *server, uint32_t time, double dx, double dy,
                             double raw_x, double raw_y)
{
    const double values[] = {dx, dy, raw_x, raw_y};
    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link) {
        uint32_t selected = client->xi_masks[XIAllDevices] |
            client->xi_masks[XIAllMasterDevices] | client->xi_masks[2] | client->xi_masks[4];
        if (!(selected & (1u << XI_RawMotion)))
            continue;
        uint8_t *out = queue_sized_event(client, GenericEvent, 68);
        if (!out)
            continue;
        out[1] = X11_XINPUT;
        put32(client, out + 4, 9);
        put16(client, out + 8, XI_RawMotion);
        put16(client, out + 10, 2);
        put32(client, out + 12, time);
        put16(client, out + 20, 4);
        put16(client, out + 22, 1);
        out[32] = 3;
        for (size_t i = 0; i < 4; ++i) {
            uint64_t fixed = (int64_t)(values[i] * 4294967296.0);
            put32(client, out + 36 + 8 * i, fixed >> 32);
            put32(client, out + 40 + 8 * i, fixed);
        }
    }
}

static void raw_input(struct x12_x11 *server, const struct x12_input_event *event)
{
    unsigned type, detail, device;
    if (event->kind == X12_KEYBOARD_KEY && event->code <= 247) {
        type = event->pressed ? XI_RawKeyPress : XI_RawKeyRelease;
        detail = event->code + X11_MIN_KEYCODE;
        device = 3;
    } else if (pointer_button_event(event)) {
        type = event->pressed ? XI_RawButtonPress : XI_RawButtonRelease;
        detail = event->kind == X12_POINTER_SCROLL ? event->code : x11_button(event->code);
        if (!detail)
            return;
        device = 2;
    } else {
        return;
    }
    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link) {
        uint32_t selected = client->xi_masks[XIAllDevices] |
            client->xi_masks[XIAllMasterDevices] | client->xi_masks[device] | client->xi_masks[device + 2];
        if (!(selected & (1u << type)))
            continue;
        if (event->repeat && !event->pressed && (client->xkb_flags & XkbPCF_DetectableAutoRepeatMask))
            continue;
        uint8_t *out = queue_sized_event(client, GenericEvent, 32);
        if (!out)
            continue;
        out[1] = X11_XINPUT;
        if (event->repeat && event->pressed)
            put32(client, out + 24, XIKeyRepeat);
        put16(client, out + 8, type);
        put16(client, out + 10, device);
        put32(client, out + 12, event->time);
        put32(client, out + 16, detail);
        put16(client, out + 20, device + 2);
    }
}

static void window_input(struct x12_window *view, const struct x12_input_event *event)
{
    struct x11_window *window = wl_container_of(view, window, view);
    struct x12_x11 *server = window->owner->server;
    raw_input(server, event);
    if (server->pointer_frozen && event->kind != X12_KEYBOARD_KEY) {
        if (event->kind == X12_POINTER_ENTER || event->kind == X12_POINTER_LEAVE)
            return;
        struct x11_pointer_event *pending = NULL;
        if (event->kind == X12_POINTER_MOTION && !wl_list_empty(&server->frozen_pointer_events)) {
            struct x11_pointer_event *last = wl_container_of(server->frozen_pointer_events.prev,
                                                             last, link);
            if (last->event.kind == X12_POINTER_MOTION)
                pending = last;
        }
        if (!pending) {
            if (server->frozen_pointer_count >= 1024)
                return;
            pending = malloc(sizeof(*pending));
            if (!pending)
                return;
            wl_list_insert(server->frozen_pointer_events.prev, &pending->link);
            ++server->frozen_pointer_count;
        }
        pending->window = window->id;
        pending->event = *event;
        if (!event->forwarded) {
            pending->event.root_x = view->server->cursor.x;
            pending->event.root_y = view->server->cursor.y;
            pending->event.buttons = view->server->pointer_grab_buttons;
        }
        return;
    }
    dispatch_window_input(view, event, false);
    if (server->sync_pointer_grab && server->pointer_freeze_on_button &&
        pointer_button_event(event))
        server->pointer_frozen = true;
}

bool x12_x11_owner_events(struct x12_window *view)
{
    struct x11_window *window = wl_container_of(view, window, view);
    return view->input == window_input && window->active_grab.client && window->active_grab.owner_events;
}

struct x12_window *x12_x11_proxy_view(struct x12_window *window)
{
    return &window->x11_proxy->view;
}

/* Crossing events do not propagate. Notify each intermediate window up to
 * the common ancestor, including a reparenting WM's frame around a client. */
void x12_x11_crossing(struct x12_window *from, struct x12_window *to,
                      uint32_t time, uint32_t modifiers)
{
    struct x11_window *old = from ? wl_container_of(from, old, view) : NULL;
    struct x11_window *next = to ? wl_container_of(to, next, view) : NULL;
    struct x11_window *path[X11_MAX_WINDOWS];
    size_t depth = 0;
    struct x11_window *common = next;
    while (common && !window_descends_from(old, common)) {
        path[depth++] = common;
        common = common->parent;
    }
    bool linear = common == old || common == next;
    struct x12_input_event event = {
        .kind = X12_POINTER_LEAVE, .time = time, .modifiers = modifiers,
        .crossing_detail = linear ? NotifyAncestor : NotifyNonlinear,
    };
    if (old && old == common) {
        event.crossing_detail = NotifyInferior;
        event.crossing_child = depth ? path[depth - 1]->id : None;
        window_input(&old->view, &event);
    }
    for (struct x11_window *w = old; w && w != common; w = w->parent) {
        window_input(&w->view, &event);
        event.crossing_detail = linear ? NotifyVirtual : NotifyNonlinearVirtual;
    }
    event.kind = X12_POINTER_ENTER;
    if (next && next == common) {
        event.crossing_detail = NotifyInferior;
        event.crossing_child = None;
        window_input(&next->view, &event);
    }
    while (depth) {
        struct x11_window *w = path[--depth];
        event.crossing_detail = depth ? (linear ? NotifyVirtual : NotifyNonlinearVirtual) :
                                        (linear ? NotifyAncestor : NotifyNonlinear);
        event.crossing_child = depth ? path[depth - 1]->id : None;
        window_input(&w->view, &event);
    }
}

static void drain_pointer_events(struct x12_x11 *server, struct wl_list *events)
{
    while (!server->pointer_frozen && !wl_list_empty(events)) {
        struct x11_pointer_event *pending = wl_container_of(events->next, pending, link);
        wl_list_remove(&pending->link);
        if (events == &server->frozen_pointer_events)
            --server->frozen_pointer_count;
        struct x11_window *target = server->keyboard_pointer_freeze ? NULL : server->sync_pointer_grab;
        if (!target && pending->event.forwarded)
            target = find_window(server, pending->window);
        if (!target && !pending->event.forwarded)
            target = window_at_point(server->compositor, pending->event.root_x, pending->event.root_y);
        if (target)
            dispatch_window_input(&target->view, &pending->event, true);
        if (server->sync_pointer_grab && server->pointer_freeze_on_button &&
            pointer_button_event(&pending->event))
            server->pointer_frozen = true;
        free(pending);
    }
}

static struct x11_client *redirect_manager(struct x12_x11 *server,
                                          struct x11_window *parent)
{
    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link) {
        uint32_t mask = parent ? parent->events[client->slot] : client->root_events;
        if (!client->closing && mask & SubstructureRedirectMask)
            return client;
    }
    return NULL;
}

static uint32_t root_event_mask(struct x12_x11 *server)
{
    uint32_t mask = 0;
    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link)
        mask |= client->root_events;
    return mask;
}

static uint32_t sibling_below(struct x11_window *window)
{
    if (window->sibling.prev == children_of(window->owner->server, window->parent))
        return None;
    struct x11_window *below = wl_container_of(window->sibling.prev, below, sibling);
    return below->id;
}

static void send_structure(struct x11_client *client, struct x11_window *window,
                           uint8_t type, uint32_t event_id)
{
    uint8_t *out = queue_event(client, type);
    if (!out)
        return;
    put32(client, out + 4, event_id);
    put32(client, out + 8, window->id);
    switch (type) {
    case CreateNotify:
        put16(client, out + 12, (uint16_t)window->x);
        put16(client, out + 14, (uint16_t)window->y);
        put16(client, out + 16, window->width);
        put16(client, out + 18, window->height);
        put16(client, out + 20, window->border_width);
        out[22] = window->override_redirect;
        break;
    case MapNotify:
        out[12] = window->override_redirect;
        break;
    case ReparentNotify:
        put32(client, out + 12, window->parent ? window->parent->id : X11_ROOT);
        put16(client, out + 16, (uint16_t)window->x);
        put16(client, out + 18, (uint16_t)window->y);
        out[20] = window->override_redirect;
        break;
    case CirculateNotify:
        put32(client, out + 12, window->parent ? window->parent->id : X11_ROOT);
        out[16] = window->sibling.next == children_of(window->owner->server, window->parent)
            ? PlaceOnTop : PlaceOnBottom;
        break;
    case GravityNotify:
        put16(client, out + 12, (uint16_t)window->x);
        put16(client, out + 14, (uint16_t)window->y);
        break;
    case ConfigureNotify:
        put32(client, out + 12, sibling_below(window));
        put16(client, out + 16, (uint16_t)window->x);
        put16(client, out + 18, (uint16_t)window->y);
        put16(client, out + 20, window->width);
        put16(client, out + 22, window->height);
        put16(client, out + 24, window->border_width);
        out[26] = window->override_redirect;
        break;
    }
}

static void structure_parent_event(struct x11_window *window,
                                   struct x11_window *parent, uint8_t type)
{
    struct x11_client *client;
    wl_list_for_each(client, &window->owner->server->clients, link) {
        uint32_t mask = parent ? parent->events[client->slot] : client->root_events;
        if (mask & SubstructureNotifyMask)
            send_structure(client, window, type, parent ? parent->id : X11_ROOT);
    }
}

static void send_visibility(struct x11_window *window, uint8_t state)
{
    if (window->visibility_valid && window->visibility == state)
        return;
    window->visibility_valid = true;
    window->visibility = state;
    struct x11_client *client;
    wl_list_for_each(client, &window->owner->server->clients, link) {
        if (window->events[client->slot] & VisibilityChangeMask) {
            uint8_t *out = queue_event(client, VisibilityNotify);
            if (out) {
                put32(client, out + 4, window->id);
                out[8] = state;
            }
        }
    }
}

/* Window visibility excludes occlusion by inferiors, but includes clipping by
 * ancestors and occlusion by higher siblings at every level of the tree. */
static void update_window_visibility(struct wl_list *children, int x, int y,
                                     pixman_region32_t *visible, bool viewable)
{
    struct x11_window *window;
    wl_list_for_each_reverse(window, children, sibling) {
        if (!viewable || !window->mapped || window->input_only) {
            window->visibility_valid = false;
            if (!wl_list_empty(&window->children))
                update_window_visibility(&window->children, x, y, visible, false);
            continue;
        }
        int wx = x + window->x, wy = y + window->y;
        unsigned border = window->border_width;
        unsigned width = window->width + 2 * border, height = window->height + 2 * border;
        if (window->exported && !window->parent) {
            pixman_region32_t inner;
            pixman_region32_init_rect(&inner, wx + (int)border, wy + (int)border,
                                     window->width, window->height);
            send_visibility(window, VisibilityUnobscured);
            update_window_visibility(&window->children, wx + (int)border, wy + (int)border, &inner, true);
            pixman_region32_fini(&inner);
            continue;
        }
        pixman_region32_t region;
        pixman_region32_init_rect(&region, wx, wy, width, height);
        pixman_box32_t bounds = {wx, wy, wx + (int)width, wy + (int)height};
        pixman_region_overlap_t overlap = pixman_region32_contains_rectangle(visible, &bounds);
        send_visibility(window, overlap == PIXMAN_REGION_IN ? VisibilityUnobscured :
                        overlap == PIXMAN_REGION_PART ? VisibilityPartiallyObscured :
                        VisibilityFullyObscured);
        pixman_region32_t inner;
        pixman_region32_init(&inner);
        pixman_region32_intersect_rect(&inner, visible, wx + (int)border, wy + (int)border,
                                      window->width, window->height);
        update_window_visibility(&window->children, wx + (int)border, wy + (int)border, &inner, true);
        pixman_region32_fini(&inner);
        pixman_region32_subtract(visible, visible, &region);
        pixman_region32_fini(&region);
    }
}

static void refresh_window_visibility(void *data)
{
    struct x12_x11 *server = data;
    server->visibility_idle = NULL;
    pixman_region32_t screen;
    pixman_region32_init_rect(&screen, 0, 0, server->width, server->height);
    update_window_visibility(&server->roots, 0, 0, &screen, true);
    pixman_region32_fini(&screen);
    if (!server->compositor->nested_wayland)
        x12_pointer_recheck(server->compositor, monotonic_ms());
}

static void present_structure(struct x11_client *client, struct x11_window *window, uint8_t type)
{
    if (type == DestroyNotify && client->presentation.window == window->id)
        cancel_presentation(client);
    if (type != ConfigureNotify && type != DestroyNotify)
        return;
    for (size_t i = 0; i < sizeof(client->present) / sizeof(client->present[0]); i++) {
        struct present_subscription *sub = &client->present[i];
        if (!sub->id || sub->window != window->id)
            continue;
        if (type == DestroyNotify) {
            sub->id = 0;
            continue;
        }
        if (!(sub->mask & PresentConfigureNotifyMask))
            continue;
        uint8_t *out = queue_sized_event(client, GenericEvent, 40);
        if (!out)
            return;
        out[1] = X11_PRESENT;
        put32(client, out + 4, 2);
        put16(client, out + 8, PresentConfigureNotify);
        put32(client, out + 12, sub->id);
        put32(client, out + 16, window->id);
        put16(client, out + 20, window->x);
        put16(client, out + 22, window->y);
        put16(client, out + 24, window->width);
        put16(client, out + 26, window->height);
        put16(client, out + 32, window->width);
        put16(client, out + 34, window->height);
    }
}

static void structure_event(struct x11_window *window, uint8_t type)
{
    export_damage(window);
    struct x12_x11 *server = window->owner->server;
    if (!server->visibility_idle)
        server->visibility_idle = wl_event_loop_add_idle(server->loop, refresh_window_visibility, server);
    if (type != CreateNotify) {
        struct x11_client *client;
        wl_list_for_each(client, &window->owner->server->clients, link) {
            present_structure(client, window, type);
            if (window->events[client->slot] & StructureNotifyMask)
                send_structure(client, window, type, window->id);
        }
    }
    structure_parent_event(window, window->parent, type);
}

static void clip_fill(struct wlr_scene_buffer *fill, const struct wlr_box *clip)
{
    if (!fill) return;
    bool visible = !x12_box_empty(clip);
    wlr_scene_node_set_enabled(&fill->node, visible);
    if (!visible) return;
    wlr_scene_node_set_position(&fill->node, clip->x, clip->y);
    wlr_scene_buffer_set_dest_size(fill, clip->width, clip->height);
}

/* A child drawable is visible only within the inner bounds of its ancestors. */
static void clip_window_scene(struct x11_window *window, bool descendants)
{
    struct wlr_box clip = {-window->border_width, -window->border_width,
                          window->width + 2 * window->border_width,
                          window->height + 2 * window->border_width};
    int x = 0, y = 0;
    struct x11_window *child = window;
    for (struct x11_window *parent = window->parent; parent; parent = parent->parent) {
        x += child->x + child->border_width;
        y += child->y + child->border_width;
        struct wlr_box bounds = {-x, -y, parent->width, parent->height};
        x12_box_intersection(&clip, &clip, &bounds);
        child = parent;
    }
    clip_fill(window->border, &clip);

    struct wlr_box inner = {0, 0, window->width, window->height};
    x12_box_intersection(&clip, &clip, &inner);
    clip_fill(window->background, &clip);
    if (window->content) {
        if (window->content->buffer) {
            struct wlr_box buffer = {0, 0, window->content->buffer->width,
                                           window->content->buffer->height};
            x12_box_intersection(&clip, &clip, &buffer);
        }
        wlr_scene_node_set_enabled(&window->content->node, !x12_box_empty(&clip));
        if (!x12_box_empty(&clip)) {
            struct wlr_fbox source = {clip.x, clip.y, clip.width, clip.height};
            wlr_scene_node_set_position(&window->content->node, clip.x, clip.y);
            wlr_scene_buffer_set_source_box(window->content, &source);
            wlr_scene_buffer_set_dest_size(window->content, clip.width, clip.height);
        }
    }
    if (!descendants)
        return;
    struct x11_window *subwindow;
    wl_list_for_each(subwindow, &window->children, sibling)
        clip_window_scene(subwindow, true);
}

static void reparent_window(struct x11_window *window, struct x11_window *parent,
                            int16_t x, int16_t y)
{
    struct x11_window *previous = window->parent;
    export_damage(window);
    if (window->mapped) {
        hide_window(window);
        structure_event(window, UnmapNotify);
    }

    wl_list_remove(&window->sibling);
    attach_window(window, parent);
    if (!parent)
        window->client_frame = window->positioned = false;
    sync_pixel_subtree(window);
    window->x = x;
    window->y = y;
    wlr_scene_node_set_position(&window->view.tree->node, x + window->border_width, y + window->border_width);
    clip_window_scene(window, true);
    structure_event(window, ReparentNotify);
    if (previous != parent)
        structure_parent_event(window, previous, ReparentNotify);
    if (window->mapped) {
        wlr_scene_node_set_enabled(&window->view.tree->node, true);
        structure_event(window, MapNotify);
    }
}

static void reparent_request(struct x11_client *client)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4), parent_id = get32(client, in + 8);
    struct x11_window *window = find_window(client->server, id);
    struct x11_window *parent = find_window(client->server, parent_id);
    if (!window || (parent_id != X11_ROOT && !parent)) {
        request_error(client, X_ReparentWindow, BadWindow, window ? parent_id : id);
        return;
    }
    if (parent && window_descends_from(parent, window)) {
        request_error(client, X_ReparentWindow, BadMatch, parent_id);
        return;
    }
    reparent_window(window, parent, (int16_t)get16(client, in + 12),
                    (int16_t)get16(client, in + 14));
}

static void save_set_request(struct x11_client *client)
{
    uint32_t id = get32(client, client->input + 4);
    struct x11_window *window = find_window(client->server, id);
    uint8_t mode = client->input[1];
    if (mode > SetModeDelete)
        request_error(client, X_ChangeSaveSet, BadValue, mode);
    else if (!window)
        request_error(client, X_ChangeSaveSet, BadWindow, id);
    else if (window->owner == client)
        request_error(client, X_ChangeSaveSet, BadMatch, id);
    else if (mode == SetModeInsert)
        window->save_set[client->slot] = true;
    else
        window->save_set[client->slot] = false;
}

static void expose_region(struct x11_window *window, pixman_region32_t *damage)
{
    int count;
    const pixman_box32_t *rects = pixman_region32_rectangles(damage, &count);
    struct x11_client *client;
    wl_list_for_each(client, &window->owner->server->clients, link) {
        if (!((window->id == X11_ROOT ? client->root_events : window->events[client->slot]) & ExposureMask))
            continue;
        for (int i = 0; i < count; ++i) {
            uint8_t *out = queue_event(client, Expose);
            if (!out)
                break;
            put32(client, out + 4, window->id);
            put16(client, out + 8, rects[i].x1);
            put16(client, out + 10, rects[i].y1);
            put16(client, out + 12, rects[i].x2 - rects[i].x1);
            put16(client, out + 14, rects[i].y2 - rects[i].y1);
            put16(client, out + 16, count - i - 1);
        }
    }
}

static void expose_window_damage(struct x11_window *window, const struct wlr_box *preserved)
{
    pixman_region32_t damage;
    pixman_region32_init_rect(&damage, 0, 0, window->width, window->height);
    if (preserved && preserved->width && preserved->height) {
        pixman_region32_t retained;
        pixman_region32_init_rect(&retained, preserved->x, preserved->y,
                                  preserved->width, preserved->height);
        pixman_region32_subtract(&damage, &damage, &retained);
        pixman_region32_fini(&retained);
    }
    expose_region(window, &damage);
    pixman_region32_fini(&damage);
}

static void expose_mapped_subtree(struct x11_window *window)
{
    if (!window->mapped || window->input_only)
        return;
    expose_window_damage(window, NULL);
    struct x11_window *subwindow;
    wl_list_for_each(subwindow, &window->children, sibling)
        expose_mapped_subtree(subwindow);
}

static uint32_t window_event_mask(const struct x11_window *window)
{
    uint32_t mask = 0;
    for (size_t i = 0; i < X11_MAX_CLIENTS; ++i)
        mask |= window->events[i];
    return mask;
}

static bool get_background_tile(struct x11_client *client, uint8_t opcode,
                                uint32_t id, struct x11_pixmap **tile)
{
    *tile = NULL;
    if (id <= ParentRelative)
        return true;
    *tile = find_pixmap(client->server, id);
    if (!*tile || (*tile)->depth != 24) {
        request_error(client, opcode, *tile ? BadMatch : BadPixmap, id);
        return false;
    }
    return true;
}

static void change_window_attributes(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4), mask = get32(client, in + 8);
    struct x11_window *window = find_window(client->server, id);
    if (id != X11_ROOT && !window) {
        request_error(client, X_ChangeWindowAttributes, BadWindow, id);
        return;
    }
    uint32_t supported = CWEventMask | CWCursor | CWBackPixmap | CWBackPixel |
                         (window ? CWBorderPixel | CWOverrideRedirect | CWBitGravity | CWWinGravity | CWDontPropagate : 0);
    if (mask & ~supported) {
        request_error(client, X_ChangeWindowAttributes, BadImplementation, mask & ~supported);
        return;
    }
    unsigned count = 0;
    for (uint32_t bits = mask; bits; bits &= bits - 1)
        count++;
    if (size != 12 + 4 * count) {
        request_error(client, X_ChangeWindowAttributes, BadLength, 0);
        return;
    }

    size_t offset = 12;
    uint32_t background = window ? window->background_pixel : 0;
    uint32_t selected = window ? window->events[client->slot] : client->root_events;
    const char *cursor_name = window ? window->view.cursor_name : NULL;
    bool background_none = window && window->background_none;
    struct x11_pixmap *tile = window ? window->background_tile : NULL;
    if (mask & CWBackPixmap) {
        uint32_t pixmap = get32(client, in + offset);
        offset += 4;
        if ((window && window->input_only && pixmap != None) ||
            (!window && pixmap == ParentRelative)) {
            request_error(client, X_ChangeWindowAttributes, BadMatch, pixmap);
            return;
        }
        if (!get_background_tile(client, X_ChangeWindowAttributes, pixmap, &tile))
            return;
        background_none = pixmap == None;
        if (pixmap == ParentRelative) {
            tile = window->parent ? window->parent->background_tile : NULL;
            background_none = window->parent && window->parent->background_none;
            background = window->parent ? window->parent->background_pixel : 0;
        }
    }
    if (mask & CWBackPixel) {
        tile = NULL;
        background_none = false;
        background = get32(client, in + offset);
        offset += 4;
    }
    uint32_t border_pixel = window ? window->border_pixel : 0;
    if (mask & CWBorderPixel) {
        if (window->input_only) {
            request_error(client, X_ChangeWindowAttributes, BadMatch, id);
            return;
        }
        border_pixel = get32(client, in + offset);
        offset += 4;
    }
    uint32_t bit_gravity = window ? window->bit_gravity : ForgetGravity;
    if (mask & CWBitGravity) {
        bit_gravity = get32(client, in + offset);
        offset += 4;
        if (bit_gravity > StaticGravity) {
            request_error(client, X_ChangeWindowAttributes, BadValue, bit_gravity);
            return;
        }
    }
    uint32_t gravity = window ? window->win_gravity : NorthWestGravity;
    if (mask & CWWinGravity) {
        gravity = get32(client, in + offset);
        offset += 4;
        if (gravity > StaticGravity) {
            request_error(client, X_ChangeWindowAttributes, BadValue, gravity);
            return;
        }
    }
    bool override = window && window->override_redirect;
    if (mask & CWOverrideRedirect) {
        uint32_t value = get32(client, in + offset);
        offset += 4;
        if (value > 1) {
            request_error(client, X_ChangeWindowAttributes, BadValue, value);
            return;
        }
        override = value != 0;
    }
    if (mask & CWEventMask) {
        selected = get32(client, in + offset);
        offset += 4;
    }
    uint32_t dont_propagate = window ? window->dont_propagate : 0;
    if (mask & CWDontPropagate) {
        dont_propagate = get32(client, in + offset);
        offset += 4;
        if (dont_propagate & ~propagating_events) {
            request_error(client, X_ChangeWindowAttributes, BadValue, dont_propagate);
            return;
        }
    }
    if (mask & CWCursor) {
        uint32_t cursor_id = get32(client, in + offset);
        struct x11_cursor_resource *cursor = find_cursor(client->server, cursor_id);
        if (cursor_id && !cursor) {
            request_error(client, X_ChangeWindowAttributes, BadCursor, cursor_id);
            return;
        }
        cursor_name = cursor ? cursor->name : NULL;
    }
    if (selected & ~UINT32_C(0x01ffffff)) {
        request_error(client, X_ChangeWindowAttributes, BadValue, selected);
        return;
    }
    uint32_t *target = window ? &window->events[client->slot] : &client->root_events;
    uint32_t current = window ? window_event_mask(window) : root_event_mask(client->server);
    const uint32_t exclusive = SubstructureRedirectMask | ResizeRedirectMask | ButtonPressMask;
    if (selected & exclusive & (current & ~*target)) {
        request_error(client, X_ChangeWindowAttributes, BadAccess, id);
        return;
    }
    bool repaint_border = window && window->border && (mask & CWBorderPixel) &&
        window->border_pixel != border_pixel;
    bool repaint_background = window && window->background && !window->input_only &&
        (mask & (CWBackPixel | CWBackPixmap)) && (window->background_none != background_none ||
        (!background_none && window->background_pixel != background));
    struct x12_pixels *edge = repaint_border ? x12_solid_pixel(0xff000000u | border_pixel) : NULL;
    struct x12_pixels *face = repaint_background && !background_none ?
        x12_solid_pixel(0xff000000u | background) : NULL;
    if ((repaint_border && !edge) || (repaint_background && !background_none && !face)) {
        if (edge) x12_pixels_unref(edge);
        if (face) x12_pixels_unref(face);
        request_error(client, X_ChangeWindowAttributes, BadAlloc, id);
        return;
    }
    bool wm_changed = !window && ((*target ^ selected) & SubstructureRedirectMask);
    *target = selected;
    if (wm_changed)
        x12_wayland_set_window_manager(client->server->compositor,
                                       selected & SubstructureRedirectMask);
    if (!window && (mask & CWCursor)) {
        client->server->root_grab_window->view.cursor_name = cursor_name;
        x12_update_cursor(client->server->compositor);
    }
    if (window) {
        window->view.cursor_name = cursor_name;
        if (mask & CWCursor) {
            x12_update_cursor(client->server->compositor);
            x12_export_schedule(client->server->export);
        }
        window->border_pixel = border_pixel;
        if (edge) {
            wlr_scene_buffer_set_buffer(window->border, &edge->buffer);
            x12_pixels_unref(edge);
        }
        window->override_redirect = override;
        window->bit_gravity = bit_gravity;
        window->win_gravity = gravity;
        window->dont_propagate = dont_propagate;
        window->view.focusable = !override && !window->input_only;
    }
    if (mask & (CWBackPixel | CWBackPixmap)) {
        struct x11_window *drawable = window ? window : client->server->root_grab_window;
        if (window) export_damage(window);
        drawable->background_pixel = background;
        drawable->background_none = background_none;
        if (tile != drawable->background_tile) {
            if (tile) tile->references++;
            pixmap_unref(drawable->background_tile);
            drawable->background_tile = tile;
        }
        if (repaint_background) {
            wlr_scene_buffer_set_buffer(window->background, face ? &face->buffer : NULL);
            if (face) x12_pixels_unref(face);
        }
    }
}

static void create_window(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    const uint32_t supported = CWBackPixmap | CWBackPixel | CWBorderPixel |
                               CWOverrideRedirect | CWEventMask | CWColormap | CWCursor | CWBitGravity | CWBackingStore | CWSaveUnder |
                               CWWinGravity | CWDontPropagate;
    uint32_t id = get32(client, in + 4);
    uint32_t parent_id = get32(client, in + 8);
    struct x11_window *parent = find_window(client->server, parent_id);
    uint16_t width = get16(client, in + 16), height = get16(client, in + 18);
    uint16_t class = get16(client, in + 22);
    uint32_t visual = get32(client, in + 24);
    uint32_t mask = get32(client, in + 28);
    if (!resource_id_available(client, id)) {
        request_error(client, X_CreateWindow, BadIDChoice, id);
        return;
    }
    if (parent_id != X11_ROOT && !parent) {
        request_error(client, X_CreateWindow, BadWindow, parent_id);
        return;
    }
    if (!width || !height) {
        request_error(client, X_CreateWindow, BadValue, 0);
        return;
    }
    bool input_only = class == InputOnly;
    if ((input_only && (in[1] || get16(client, in + 20))) ||
        (!input_only && in[1] && in[1] != 24) ||
        (class && class != InputOutput && !input_only) ||
        (visual && visual != X11_VISUAL && visual != X11_SINGLE_VISUAL) ||
        (mask & ~supported)) {
        if (client->server->debug)
            fprintf(stderr, "x12: CreateWindow depth=%u class=%u visual=%#x border=%u attributes=%#x\n",
                    in[1], class, visual, get16(client, in + 20), mask);
        request_error(client, X_CreateWindow, BadImplementation, 0);
        return;
    }

    uint32_t background = 0, events = 0;
    uint32_t border_pixel = parent ? parent->border_pixel : 0;
    struct x11_pixmap *tile = NULL;
    uint16_t border_width = get16(client, in + 20);
    bool override = false, background_none = true;
    uint8_t bit_gravity = ForgetGravity, win_gravity = NorthWestGravity;
    uint32_t dont_propagate = 0;
    const char *cursor_name = parent ? parent->view.cursor_name : NULL;
    size_t offset = 32;
    uint32_t colormap = parent && parent->colormap ? parent->colormap : X11_COLORMAP;
    for (uint32_t bits = mask; bits; bits &= bits - 1) {
        if (offset + 4 > size) {
            request_error(client, X_CreateWindow, BadLength, 0);
            return;
        }
        uint32_t bit = bits & (0u - bits);
        uint32_t value = get32(client, in + offset);
        if (bit == CWBackPixel) {
            tile = NULL;
            background = value;
            background_none = false;
        }
        else if (bit == CWBorderPixel)
            border_pixel = value;
        else if ((bit == CWBackingStore && value > Always) ||
                 (bit == CWSaveUnder && value > 1)) {
            request_error(client, X_CreateWindow, BadValue, value);
            return;
        } else if (bit == CWEventMask)
            events = value;
        else if (bit == CWBitGravity) {
            if (value > StaticGravity) {
                request_error(client, X_CreateWindow, BadValue, value);
                return;
            }
            bit_gravity = value;
        } else if (bit == CWWinGravity) {
            if (value > StaticGravity) {
                request_error(client, X_CreateWindow, BadValue, value);
                return;
            }
            win_gravity = value;
        } else if (bit == CWDontPropagate) {
            if (value & ~propagating_events) {
                request_error(client, X_CreateWindow, BadValue, value);
                return;
            }
            dont_propagate = value;
        } else if (bit == CWOverrideRedirect)
            override = value != 0;
        else if (bit == CWCursor && value) {
            struct x11_cursor_resource *cursor = find_cursor(client->server, value);
            if (!cursor) {
                request_error(client, X_CreateWindow, BadCursor, value);
                return;
            }
            cursor_name = cursor->name;
        } else if (bit == CWBackPixmap) {
            if (input_only && value != None) {
                request_error(client, X_CreateWindow, BadMatch, value);
                return;
            }
            if (!get_background_tile(client, X_CreateWindow, value, &tile))
                return;
            background_none = value == None;
            if (value == ParentRelative && parent) {
                background_none = parent->background_none;
                tile = parent->background_tile;
                background = parent->background_pixel;
            }
        } else if (bit == CWColormap) {
            if (value && !valid_colormap(client->server, value)) {
                request_error(client, X_CreateWindow, BadColor, value);
                return;
            }
            colormap = value ? value : colormap;
        }
        offset += 4;
    }
    if (offset != size) {
        request_error(client, X_CreateWindow, BadLength, 0);
        return;
    }
    if (client->server->window_count >= X11_MAX_WINDOWS) {
        if (client->server->debug)
            fprintf(stderr, "x12: window limit reached (%u)\n", client->server->window_count);
        request_error(client, X_CreateWindow, BadAlloc, 0);
        return;
    }

    struct x11_window *window = calloc(1, sizeof(*window));
    if (!window || !x12_window_init(&window->view, client->server->compositor, NULL)) {
        free(window);
        request_error(client, X_CreateWindow, BadAlloc, 0);
        return;
    }
    window->colormap = colormap;
    window->visual = visual ? visual : parent && parent->visual ? parent->visual : X11_VISUAL;
    if (border_width) {
        window->border = x12_scene_fill(window->view.tree,
            width + 2 * border_width, height + 2 * border_width, 0xff000000u | border_pixel);
        if (!window->border) {
            wlr_scene_node_destroy(&window->view.tree->node);
            free(window);
            request_error(client, X_CreateWindow, BadAlloc, 0);
            return;
        }
        wlr_scene_node_set_position(&window->border->node, -border_width, -border_width);
    }
    /* InputOnly windows participate in scene picking with no visible fill. */
    window->background = x12_scene_fill(window->view.tree, width, height,
        input_only || background_none ? 0 : 0xff000000u | background);
    if (!window->background) {
        wlr_scene_node_destroy(&window->view.tree->node);
        free(window);
        request_error(client, X_CreateWindow, BadAlloc, 0);
        return;
    }

    window->id = id;
    window->owner = client;
    window->x = (int16_t)get16(client, in + 12);
    window->y = (int16_t)get16(client, in + 14);
    window->width = width;
    window->height = height;
    window->events[client->slot] = events;
    window->background_pixel = background;
    window->background_none = background_none;
    window->background_tile = tile;
    if (tile)
        tile->references++;
    window->override_redirect = override;
    window->bit_gravity = bit_gravity;
    window->win_gravity = win_gravity;
    window->dont_propagate = dont_propagate;
    window->border_width = border_width;
    window->border_pixel = border_pixel;
    window->input_only = input_only;
    window->view.focusable = !override && !input_only;
    window->view.cursor_name = cursor_name;
    window->view.activate = window_activate;
    window->view.input = window_input;
    wlr_scene_node_set_position(&window->view.tree->node, window->x + border_width, window->y + border_width);
    wl_list_init(&window->properties);
    wl_list_init(&window->pending_link);
    register_window(window, parent);
    clip_window_scene(window, false);
    structure_event(window, CreateNotify);
}

static struct x11_property *export_property(struct x11_window *window, const char *name);

/* i3 honors Motif border hints but ignores client positioning while tiled.
 * Only promote explicitly positioned, self-decorated normal windows, once
 * per managed lifetime. Leave subsequent layout decisions to the user. */
static void position_client_frame(struct x11_window *window)
{
    if (!window->mapped || window->override_redirect ||
        !window->parent || window->input_only || window->wayland)
        return;
    struct x12_x11 *server = window->owner->server;
    struct x11_client *wm = window->parent->owner;
    if (wm == window->owner || wm != redirect_manager(server, NULL))
        return;
    uint32_t atom;
    window->client_frame = false;
    struct x11_property *motif = export_property(window, "_MOTIF_WM_HINTS");
    struct x11_property *size = export_property(window, "WM_NORMAL_HINTS");
    struct x11_property *type = export_property(window, "_NET_WM_WINDOW_TYPE");
    uint32_t flags, decorations, position;
    if (!motif || motif->format != 32 || motif->size < 12 ||
        !size || size->format != 32 || size->size < 4)
        return;
    memcpy(&flags, motif->value, 4);
    memcpy(&decorations, motif->value + 8, 4);
    memcpy(&position, size->value, 4);
    if (!(flags & 2) || decorations || !(position & 1)) /* MWM_HINTS_DECORATIONS, USPosition */
        return;
    if (type && (type->format != 32 || type->size < 4 ||
        !x11_atom_intern(&server->atoms, "_NET_WM_WINDOW_TYPE_NORMAL", 26, true, &atom) ||
        memcmp(type->value, &atom, 4)))
        return;

    window->client_frame = true;
    if (window->positioned)
        return;
    if (!x11_atom_intern(&server->atoms, "I3_SOCKET_PATH", 14, true, &atom))
        return;
    struct x11_property *path = x11_property_find(&server->root_properties, atom);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (!path || path->format != 8 || !path->size || path->size >= sizeof(addr.sun_path) ||
        path->value[0] != '/')
        return;
    memcpy(addr.sun_path, path->value, path->size);
    char command[80];
    snprintf(command, sizeof(command), "[id=%u] floating enable, border none", window->id);
    int fd = x12_i3_command(&addr, wm->pid, command);
    window->positioned = fd >= 0;
    if (fd >= 0) close(fd);
}

static bool fit_menu(struct x11_window *window, int16_t *x, int16_t *y,
                     unsigned width, unsigned height, unsigned border)
{
    struct x12_x11 *server = window->owner->server;
    if (window->parent || !window->override_redirect || window->input_only ||
        x12_export_ready(server->export)) return false;

    /* Override-redirect also covers drag icons, panels and invisible helpers.
     * Only move menu-like surfaces. Legacy popup shells use WM_TRANSIENT_FOR. */
    struct x11_property *type = export_property(window, "_NET_WM_WINDOW_TYPE");
    if (type && type->format == 32 && type->size >= 4) {
        uint32_t atom;
        size_t length;
        memcpy(&atom, type->value, sizeof(atom));
        const char *name = x11_atom_name(&server->atoms, atom, &length);
        if (!name || (strcmp(name, "_NET_WM_WINDOW_TYPE_POPUP_MENU") &&
                      strcmp(name, "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU") &&
                      strcmp(name, "_NET_WM_WINDOW_TYPE_MENU") &&
                      strcmp(name, "_NET_WM_WINDOW_TYPE_COMBO") &&
                      strcmp(name, "_NET_WM_WINDOW_TYPE_TOOLTIP"))) return false;
    } else if (!export_property(window, "WM_TRANSIENT_FOR")) {
        return false;
    }

    struct wlr_box bounds = x12_popup_bounds(server->compositor, *x, *y);
    struct wlr_box box = {*x, *y, width + 2 * border, height + 2 * border};
    x12_fit_popup(&box, &bounds);
    if (box.x == *x && box.y == *y) return false;
    *x = box.x;
    *y = box.y;
    return true;
}

static void place_menu(struct x11_window *window)
{
    unsigned border = window->border_width;
    if (!fit_menu(window, &window->x, &window->y, window->width, window->height, border))
        return;
    wlr_scene_node_set_position(&window->view.tree->node, window->x + (int)border,
                                window->y + (int)border);
    structure_event(window, ConfigureNotify);
}

static void window_request(struct x11_client *client, uint8_t opcode, uint32_t id)
{
    struct x11_window *window = find_window(client->server, id);
    if (id == X11_ROOT && opcode == X_MapWindow)
        return;
    if (!window) {
        request_error(client, opcode, BadWindow, id);
        return;
    }
    struct x11_client *manager = redirect_manager(client->server, window->parent);
    if (opcode == X_DestroyWindow) {
        if (window->owner != client) {
            request_error(client, opcode, BadAccess, id);
            return;
        }
        window_destroy(window);
    } else if (opcode == X_UnmapWindow) {
        if (window->mapped) {
            window->mapped = false;
            x12_x11_constrain_pointer(client->server->compositor);
            release_pointer_grab(window);
            hide_window(window);
            structure_event(window, UnmapNotify);
        }
    } else if (!window->mapped) {
        if (manager && manager != client && !window->override_redirect) {
            send_structure(manager, window, MapRequest, window->parent ? window->parent->id : X11_ROOT);
            return;
        }
        place_menu(window);
        window->mapped = true;
        initialize_window_background(window);
        /* Export runs at idle. A mapped toplevel must never briefly take
         * the parent compositor's pointer or cover its output. */
        bool nested = !window->parent && !window->wayland && x12_export_ready(client->server->export);
        wlr_scene_node_set_enabled(&window->view.tree->node, !nested);
        structure_event(window, MapNotify);
        position_client_frame(window);
        if (window_viewable(window))
            expose_mapped_subtree(window);
    }
}

static void circulate(struct x11_client *client, struct x11_window *parent, uint8_t direction)
{
    if (direction != RaiseLowest && direction != LowerHighest) {
        request_error(client, X_CirculateWindow, BadValue, direction);
        return;
    }
    struct wl_list *stack = children_of(client->server, parent);
    bool raise = direction == RaiseLowest;
    /* Search from the requested end for the first overlapping pair. */
    for (struct wl_list *i = raise ? stack->next : stack->prev; i != stack;
         i = raise ? i->next : i->prev) {
        struct x11_window *window = wl_container_of(i, window, sibling);
        for (struct wl_list *j = raise ? i->next : i->prev; j != stack;
             j = raise ? j->next : j->prev) {
            struct x11_window *other = wl_container_of(j, other, sibling);
            if (!overlaps(window, other)) continue;
            struct x11_client *manager = redirect_manager(client->server, parent);
            if (manager && manager != client) {
                uint8_t *out = queue_event(manager, CirculateRequest);
                if (out) {
                    put32(manager, out + 4, parent ? parent->id : X11_ROOT);
                    put32(manager, out + 8, window->id);
                    out[16] = raise ? PlaceOnTop : PlaceOnBottom;
                }
            } else if (restack(window, NULL, raise ? Above : Below)) {
                structure_event(window, CirculateNotify);
            }
            return;
        }
    }
}

static void subwindows_request(struct x11_client *client, uint8_t opcode, uint32_t id)
{
    struct x11_window *parent = find_window(client->server, id);
    if (!parent && id != X11_ROOT) {
        request_error(client, opcode, BadWindow, id);
        return;
    }
    struct x11_window *child;
    struct wl_list *children = children_of(client->server, parent);
    if (opcode == X_CirculateWindow) {
        circulate(client, parent, client->input[1]);
        return;
    }
    if (opcode == X_MapSubwindows) {
        wl_list_for_each_reverse(child, children, sibling)
            window_request(client, X_MapWindow, child->id);
        return;
    }
    if (opcode == X_DestroySubwindows) {
        /* Apply the same ownership rule as DestroyWindow before deleting any child. */
        wl_list_for_each(child, children, sibling) {
            if (child->owner != client) {
                request_error(client, opcode, BadAccess, child->id);
                return;
            }
        }
    }
    /* DestroySubwindows unmaps the entire group before the first DestroyNotify. */
    wl_list_for_each(child, children, sibling)
        window_request(client, X_UnmapWindow, child->id);
    if (opcode == X_DestroySubwindows) {
        while (!wl_list_empty(children)) {
            child = wl_container_of(children->next, child, sibling);
            window_destroy(child);
        }
    }
}

static void resize_children(struct x11_window *window, int dx, int dy, int dw, int dh)
{
    struct x11_window *child;
    wl_list_for_each(child, &window->children, sibling) {
        int x = child->x, y = child->y;
        unsigned gravity = child->win_gravity;
        if (gravity == UnmapGravity) {
            if (child->mapped) {
                child->mapped = false;
                release_pointer_grab(child);
                hide_window(child);
                structure_event(child, UnmapNotify);
            }
            continue;
        }
        if (gravity == StaticGravity) {
            x -= dx;
            y -= dy;
        } else {
            unsigned position = gravity - NorthWestGravity;
            x += dw * (int)(position % 3) / 2;
            y += dh * (int)(position / 3) / 2;
        }
        if (x == child->x && y == child->y)
            continue;
        child->x = x;
        child->y = y;
        wlr_scene_node_set_position(&child->view.tree->node,
            child->x + child->border_width, child->y + child->border_width);
        structure_event(child, GravityNotify);
    }
}

static void configure_window(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4);
    uint16_t mask = get16(client, in + 8);
    struct x11_window *window = find_window(client->server, id);
    if (!window) {
        if (id != X11_ROOT)
            request_error(client, X_ConfigureWindow, BadWindow, id);
        return;
    }
    if (mask & ~(CWX | CWY | CWWidth | CWHeight | CWBorderWidth | CWSibling | CWStackMode)) {
        request_error(client, X_ConfigureWindow, BadValue, mask);
        return;
    }

    int16_t x = window->x, y = window->y;
    uint16_t width = window->width, height = window->height, border = window->border_width;
    uint32_t sibling_id = None, mode = Above;
    unsigned values = 0;
    for (uint16_t bits = mask; bits; bits &= bits - 1)
        values++;
    if (size != 12 + 4 * values) {
        request_error(client, X_ConfigureWindow, BadLength, 0);
        return;
    }
    size_t offset = 12;
    for (uint32_t bits = mask; bits; bits &= bits - 1) {
        uint32_t value = get32(client, in + offset);
        switch (bits & (0u - bits)) {
        case CWX: x = (int16_t)value; break;
        case CWY: y = (int16_t)value; break;
        case CWWidth: width = (uint16_t)value; break;
        case CWHeight: height = (uint16_t)value; break;
        case CWBorderWidth: border = (uint16_t)value; break;
        case CWSibling: sibling_id = value; break;
        case CWStackMode: mode = value; break;
        }
        offset += 4;
    }
    if (!width || !height || mode > Opposite) {
        request_error(client, X_ConfigureWindow, BadValue, mode > Opposite ? mode : 0);
        return;
    }
    struct x11_window *sibling = find_window(client->server, sibling_id);
    if (mask & CWSibling) {
        if (!sibling || sibling == window || sibling->parent != window->parent ||
            !(mask & CWStackMode)) {
            request_error(client, X_ConfigureWindow, sibling ? BadMatch : BadWindow, sibling_id);
            return;
        }
    }

    struct x11_client *manager = redirect_manager(client->server, window->parent);
    if (manager && manager != client && !window->override_redirect && mask) {
        uint8_t *out = queue_event(manager, ConfigureRequest);
        if (out) {
            out[1] = mode;
            put32(manager, out + 4, window->parent ? window->parent->id : X11_ROOT);
            put32(manager, out + 8, id);
            put32(manager, out + 12, sibling_id);
            put16(manager, out + 16, (uint16_t)x);
            put16(manager, out + 18, (uint16_t)y);
            put16(manager, out + 20, width);
            put16(manager, out + 22, height);
            put16(manager, out + 24, border);
            put16(manager, out + 26, mask);
        }
        return;
    }
    if (window->input_only && (mask & CWBorderWidth)) {
        request_error(client, X_ConfigureWindow, BadMatch, id);
        return;
    }
    if (window->exported && !window->parent && (mask & (CWWidth | CWHeight))) {
        /* The nested compositor owns the tile geometry. Report the actual
         * dimensions when denying a different size, without echoing a
         * ConfigureNotify for requests that already match the window. */
        bool denied = width != window->width || height != window->height;
        width = window->width;
        height = window->height;
        if (denied && x == window->x && y == window->y)
            structure_event(window, ConfigureNotify);
    }
    bool adjusted = window->mapped && (mask & (CWX | CWY | CWWidth | CWHeight | CWBorderWidth)) &&
        fit_menu(window, &x, &y, width, height, border);
    bool resized = width != window->width || height != window->height;
    bool moved = x != window->x || y != window->y;
    bool border_changed = border != window->border_width;
    struct wlr_scene_buffer *new_border = NULL;
    if (border_changed && border && !window->border) {
        new_border = x12_scene_fill(window->view.tree,
            width + 2 * border, height + 2 * border, 0xff000000u | window->border_pixel);
        if (!new_border) {
            request_error(client, X_ConfigureWindow, BadAlloc, 0);
            return;
        }
        x12_scene_stack(&new_border->node, NULL, X12_BELOW);
    }
    struct wlr_box preserved = {0};
    if (resized && !resize_window_pixels(window, width, height,
                                        x - window->x, y - window->y, &preserved)) {
        if (new_border)
            wlr_scene_node_destroy(&new_border->node);
        request_error(client, X_ConfigureWindow, BadAlloc, 0);
        return;
    }
    if (resized) {
        resize_children(window, x - window->x, y - window->y,
                        width - window->width, height - window->height);
        window->width = width;
        window->height = height;
        if (window->mapped)
            initialize_window_background(window);
    }
    if (new_border)
        window->border = new_border;
    if (window->border && !border) {
        wlr_scene_node_destroy(&window->border->node);
        window->border = NULL;
    }
    window->border_width = border;
    if (moved || border_changed) {
        window->x = x;
        window->y = y;
        wlr_scene_node_set_position(&window->view.tree->node, x + window->border_width, y + window->border_width);
    }
    bool reordered = (mask & CWStackMode) && restack(window, sibling, mode);
    /* A top-level move translates the entire subtree without changing its
     * clipping against X11 ancestors. */
    if (resized || border_changed || (moved && window->parent))
        clip_window_scene(window, true);
    if (adjusted || resized || moved || border_changed || reordered)
        structure_event(window, ConfigureNotify);
    if (resized && window->wayland && window->wayland->configure_size)
        window->wayland->configure_size(window->wayland, width, height);
    if (resized && window->mapped)
        expose_window_damage(window, window->bit_gravity == ForgetGravity ? NULL : &preserved);
}

static struct x11_pixmap *allocate_pixmap(struct x11_client *client, uint32_t id,
                                          uint16_t width, uint16_t height, uint8_t depth, int fd)
{
    size_t count = (size_t)width * height;
    struct x12_x11 *server = client->server;
    if (count > X11_MAX_BACKING_PIXELS - server->backing_pixels ||
        server->pixmap_count >= X11_MAX_PIXMAPS) {
        if (server->debug)
            fprintf(stderr, "x12: pixmap budget: %u pixmaps, %zu backing pixels, request %ux%u\n",
                    server->pixmap_count, server->backing_pixels, width, height);
        return NULL;
    }
    struct x11_pixmap *pixmap = calloc(1, sizeof(*pixmap));
    if (!pixmap)
        return NULL;
    pixmap->dma_fd = fd;
    pixmap->pixels = fd < 0 ? x12_pixels_create(width, height) : x12_pixels_map(width, height, fd);
    if (!pixmap->pixels) {
        free(pixmap);
        return NULL;
    }
    pixmap->owner = client;
    pixmap->server = server;
    pixmap->id = id;
    pixmap->references = 1;
    pixmap->width = width;
    pixmap->height = height;
    pixmap->depth = depth;
    wl_list_insert(&server->pixmaps, &pixmap->link);
    server->backing_pixels += count;
    server->pixmap_count++;
    return pixmap;
}

static void pixmap_request(struct x11_client *client, uint8_t opcode)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4);
    if (opcode == X_FreePixmap) {
        struct x11_pixmap *pixmap = find_pixmap(client->server, id);
        if (!pixmap || glx_find(client, id))
            request_error(client, opcode, BadPixmap, id);
        else if (pixmap->owner != client)
            request_error(client, opcode, BadAccess, id);
        else
            pixmap_release_id(pixmap);
        return;
    }
    uint32_t drawable = get32(client, in + 8);
    uint16_t width = get16(client, in + 12), height = get16(client, in + 14);
    uint8_t depth = in[1];
    if (!resource_id_available(client, id)) {
        request_error(client, opcode, BadIDChoice, id);
    } else if (drawable != X11_ROOT && !find_window(client->server, drawable) &&
               !find_pixmap(client->server, drawable)) {
        request_error(client, opcode, BadDrawable, drawable);
    } else if (!width || !height || (depth != 1 && depth != 8 && depth != 24 && depth != 32)) {
        request_error(client, opcode, BadValue, !width || !height ? 0 : depth);
    } else if (!allocate_pixmap(client, id, width, height, depth, -1)) {
        request_error(client, opcode, BadAlloc, 0);
    }
}

static bool apply_gc_values(struct x11_client *client, uint8_t opcode,
                            struct x11_gc *gc, uint32_t mask, size_t offset, size_t size)
{
    const uint32_t supported = GCFunction | GCPlaneMask | GCForeground | GCBackground |
                               GCFont | GCGraphicsExposures | GCFillStyle | GCFillRule | GCStipple | GCTile | GCLineWidth | GCCapStyle | GCTileStipXOrigin | GCTileStipYOrigin | GCClipMask | GCSubwindowMode | GCClipXOrigin | GCClipYOrigin;
    if (mask & ~((UINT32_C(1) << (GCLastBit + 1)) - 1)) {
        request_error(client, opcode, BadValue, mask);
        return false;
    }
    unsigned values = 0;
    for (uint32_t bits = mask; bits; bits &= bits - 1)
        values++;
    if (size != offset + 4 * values) {
        request_error(client, opcode, BadLength, 0);
        return false;
    }
    if (mask & ~supported) {
        request_error(client, opcode, BadImplementation, mask & ~supported);
        return false;
    }

    struct x11_gc change = *gc;
    for (uint32_t bits = mask; bits; bits &= bits - 1, offset += 4) {
        uint32_t value = get32(client, client->input + offset);
        switch (bits & (0u - bits)) {
        case GCFunction:
            if (value > GXset) {
                request_error(client, opcode, BadValue, value);
                return false;
            }
            change.function = value;
            break;
        case GCPlaneMask: change.plane_mask = value; break;
        case GCFillRule:
            if (value > WindingRule) {
                request_error(client, opcode, BadValue, value);
                return false;
            }
            change.fill_rule = value;
            break;
        case GCFillStyle:
            if (value > FillOpaqueStippled) {
                request_error(client, opcode, BadImplementation, value);
                return false;
            }
            change.fill_style = value;
            break;
        case GCLineWidth: change.line_width = (uint16_t)value; break;
        case GCCapStyle:
            if (value > CapProjecting) {
                request_error(client, opcode, BadValue, value);
                return false;
            }
            change.cap_style = value;
            break;
        case GCSubwindowMode:
            if (value > IncludeInferiors) {
                request_error(client, opcode, BadValue, value);
                return false;
            }
            change.subwindow_mode = value;
            break;
        case GCClipXOrigin: change.clip_x = (int16_t)value; break;
        case GCClipYOrigin: change.clip_y = (int16_t)value; break;
        case GCTileStipXOrigin: change.tile_x = (int16_t)value; break;
        case GCTileStipYOrigin: change.tile_y = (int16_t)value; break;
        case GCClipMask: {
            struct x11_pixmap *mask_pixmap = value ? find_pixmap(client->server, value) : NULL;
            if (value && (!mask_pixmap || mask_pixmap->depth != 1)) {
                request_error(client, opcode, mask_pixmap ? BadMatch : BadPixmap, value);
                return false;
            }
            change.clip_mask = mask_pixmap;
            change.clip_enabled = mask_pixmap != NULL;
            change.clip_count = 0;
            break;
        }
        case GCTile:
        case GCStipple: {
            struct x11_pixmap *pixmap = find_pixmap(client->server, value);
            if (!pixmap || pixmap->depth != ((bits & (0u - bits)) == GCTile ? 24 : 1)) {
                request_error(client, opcode, pixmap ? BadMatch : BadPixmap, value);
                return false;
            }
            if ((bits & (0u - bits)) == GCTile)
                change.tile = pixmap;
            else
                change.stipple = pixmap;
            break;
        }
        case GCForeground: change.foreground = value; break;
        case GCBackground: change.background = value; break;
        case GCFont: {
            struct x11_font_resource *font = find_font_id(client, value);
            if (!font || font->cursor_font) {
                request_error(client, opcode, BadFont, value);
                return false;
            }
            change.font_index = font->index;
            break;
        }
        case GCGraphicsExposures:
            if (value > 1) {
                request_error(client, opcode, BadValue, value);
                return false;
            }
            change.graphics_exposures = value;
            break;
        }
    }
    if (change.stipple != gc->stipple) {
        if (change.stipple)
            change.stipple->references++;
        pixmap_unref(gc->stipple);
    }
    if (change.tile != gc->tile) {
        if (change.tile)
            change.tile->references++;
        pixmap_unref(gc->tile);
    }
    if (change.clip_mask != gc->clip_mask) {
        if (change.clip_mask)
            change.clip_mask->references++;
        pixmap_unref(gc->clip_mask);
    }
    *gc = change;
    return true;
}

static void create_gc(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4);
    uint32_t drawable = get32(client, in + 8);
    if (drawable != X11_ROOT && !find_window(client->server, drawable) &&
        !find_pixmap(client->server, drawable)) {
        request_error(client, X_CreateGC, BadDrawable, drawable);
        return;
    }
    if (!resource_id_available(client, id)) {
        request_error(client, X_CreateGC, BadIDChoice, id);
        return;
    }
    struct x11_gc *empty = NULL;
    for (size_t i = 0; i < X11_MAX_GCS; ++i) {
        if (!client->graphics_contexts[i].id) {
            empty = &client->graphics_contexts[i];
            break;
        }
    }
    if (!empty) {
        request_error(client, X_CreateGC, BadAlloc, 0);
        return;
    }
    struct x11_gc gc = {.id = id, .background = 1, .function = GXcopy,
                        .plane_mask = UINT32_MAX, .cap_style = CapButt, .graphics_exposures = true};
    if (apply_gc_values(client, X_CreateGC, &gc, get32(client, in + 12), 16, size))
        *empty = gc;
}

static void change_gc(struct x11_client *client, size_t size)
{
    uint32_t id = get32(client, client->input + 4);
    struct x11_gc *gc = find_gc(client, id);
    if (!gc) {
        request_error(client, X_ChangeGC, BadGC, id);
        return;
    }
    apply_gc_values(client, X_ChangeGC, gc, get32(client, client->input + 8), 12, size);
}

static void free_gc(struct x11_client *client, uint32_t id)
{
    for (size_t i = 0; id && i < X11_MAX_GCS; ++i) {
        if (client->graphics_contexts[i].id == id) {
            pixmap_unref(client->graphics_contexts[i].stipple);
            pixmap_unref(client->graphics_contexts[i].tile);
            pixmap_unref(client->graphics_contexts[i].clip_mask);
            client->graphics_contexts[i] = (struct x11_gc){0};
            return;
        }
    }
    request_error(client, X_FreeGC, BadGC, id);
}

/* Fixed-size runs let the compiler use vector stores even for rows
 * whose width is only known at request time. */
static void fill_span(uint32_t *dst, size_t count, uint32_t color)
{
    while (count >= 16) {
        for (unsigned i = 0; i < 16; ++i) dst[i] = color;
        dst += 16;
        count -= 16;
    }
    for (size_t i = 0; i < count; ++i) dst[i] = color;
}

static void fill_window_background(const struct x11_window *window, uint32_t *row,
                                   unsigned y, unsigned start, unsigned end)
{
    const struct x11_pixmap *tile = window->background_tile;
    if (!tile) {
        if (start < end) fill_span(row + start, end - start, window->background_pixel);
        return;
    }
    const uint32_t *tile_row = tile->pixels->data + (size_t)(y % tile->height) * tile->width;
    while (start < end) {
        unsigned offset = start % tile->width;
        unsigned count = tile->width - offset;
        if (count > end - start)
            count = end - start;
        memcpy(row + start, tile_row + offset, (size_t)count * sizeof(*row));
        start += count;
    }
}

static uint32_t *writable_pixmap(struct x11_pixmap *pixmap, bool preserve)
{
    if (!x12_pixels_writable(pixmap->pixels)) {
        struct x12_pixels *next = x12_pixels_create(pixmap->width, pixmap->height);
        if (!next) return NULL;
        if (preserve)
            memcpy(next->data, pixmap->pixels->data,
                   (size_t)pixmap->width * pixmap->height * sizeof(uint32_t));
        x12_pixels_unref(pixmap->pixels);
        pixmap->pixels = next;
    }
    return pixmap->pixels->data;
}

/* A large ZPixmap arrives as consecutive full-width requests. The rows
 * below the received prefix still belong to the previous image. Materialize
 * them only if a reader or a different drawing operation needs them. */
static void finish_upload(struct x11_window *window)
{
    if (!window->upload_rows) return;
    size_t start = (size_t)window->upload_rows * window->width;
    size_t count = (size_t)window->width * window->height - start;
    memcpy(window->pixels->data + start, window->previous->data + start, count * 4);
    window->upload_rows = window->observed_rows = 0;
}

static struct x12_pixels *upload_rows(struct x11_window *window, const struct wlr_box *rect)
{
    if (!window->pixels || rect->width != window->width || rect->y != (int)window->upload_rows)
        return NULL;
    if (!rect->y) {
        struct x12_x11 *server = window->owner->server;
        size_t count = (size_t)window->width * window->height;
        if (!window->previous) {
            if (count > X11_MAX_BACKING_PIXELS - server->backing_pixels) return NULL;
            window->previous = x12_pixels_create(window->width, window->height);
            if (!window->previous) return NULL;
            server->backing_pixels += count;
        }
        if (!x12_pixels_writable(window->previous)) return NULL;
        struct x12_pixels *next = window->previous;
        window->previous = window->pixels;
        window->pixels = next;
    }
    window->upload_rows += rect->height;
    if (window->upload_rows == window->height)
        window->upload_rows = window->observed_rows = 0;
    window->pixels_pending = true;
    return window->pixels;
}

static struct x12_pixels *writable_window(struct x11_window *window, bool preserve)
{
    finish_upload(window);
    /* A pending snapshot may still be shared with a pixmap or another window. */
    if (window->pixels_pending && x12_pixels_writable(window->pixels))
        return window->pixels;
    size_t count = (size_t)window->width * window->height;
    if (!window->pixels &&
        count > X11_MAX_BACKING_PIXELS - window->owner->server->backing_pixels)
        return NULL;

    struct x12_pixels *pixels = x12_pixels_create(window->width, window->height);
    if (!pixels || !preserve)
        return pixels;
    if (window->pixels) {
        memcpy(pixels->data, window->pixels->data, count * sizeof(*pixels->data));
    } else {
        for (unsigned y = 0; y < window->height; ++y)
            fill_window_background(window, pixels->data + (size_t)y * window->width,
                                   y, 0, window->width);
    }
    return pixels;
}

static void replace_window_pixels(struct x11_window *window, struct x12_pixels *pixels)
{
    struct x12_x11 *server = window->owner->server;
    drop_previous(window);
    if (window->pixels) {
        server->backing_pixels -=
            (size_t)window->pixels->buffer.width * window->pixels->buffer.height;
        x12_pixels_unref(window->pixels);
    }
    server->backing_pixels += (size_t)pixels->buffer.width * pixels->buffer.height;
    window->pixels = pixels;
}

static void flush_window_pixels(struct x11_window *window)
{
    wl_list_remove(&window->pending_link);
    wl_list_init(&window->pending_link);
    struct x11_window *root = window;
    while (root->parent)
        root = root->parent;
    if (root->exported)
        return;
    window->pixels_pending = false;
    struct wlr_box box = window->damage;
    pixman_region32_t damage;
    pixman_region32_init_rect(&damage, box.x, box.y, box.width, box.height);
    wlr_scene_buffer_set_buffer_with_damage(window->content, &window->pixels->buffer,
        window->content->buffer && !x12_box_empty(&box) ? &damage : NULL);
    pixman_region32_fini(&damage);
    window->damage = (struct wlr_box){0};
    clip_window_scene(window, false);
}

/* A single X11 repaint can span dozens of PutImage requests. Keep the
 * writable buffer until the next display frame, not just the next socket read. */
bool x12_x11_flush_pixels(struct x12_x11 *server, bool allow_defer)
{
    struct x11_outline *o = &server->outline;
    if (o->pending) {
        if (o->visible) {
            wlr_scene_buffer_set_buffer(o->node, &o->pixels->buffer);
            o->pending = false;
        } else {
            clear_outline(server);
        }
    }
    struct x11_window *window, *next;
    wl_list_for_each_safe(window, next, &server->pending_pixels, pending_link) {
        /* Leave a progressing upload off screen. A partial update that
         * stops growing is published on the following refresh. */
        if (allow_defer && window->upload_rows != window->observed_rows) {
            window->observed_rows = window->upload_rows;
            continue;
        }
        finish_upload(window);
        /* Keep the last complete image for one refresh while the client
         * handles Expose. Synchronous captures must see current pixels. */
        if (window->awaiting_repaint) {
            window->awaiting_repaint = false;
            if (allow_defer && window->mapped) continue;
        }
        flush_window_pixels(window);
    }
    return !wl_list_empty(&server->pending_pixels);
}

static void schedule_pixels(struct x11_window *window)
{
    if (!window->pixels_pending || !wl_list_empty(&window->pending_link))
        return;
    struct x12_x11 *server = window->owner->server;
    if (wl_list_empty(&server->pending_pixels)) {
        struct x12_monitor *entry;
        wl_list_for_each(entry, &server->compositor->layout.outputs, link)
            x12_output_schedule_frame(entry->output);
    }
    wl_list_insert(&server->pending_pixels, &window->pending_link);
}

static void sync_pixel_subtree(struct x11_window *window)
{
    struct x11_window *root = window;
    while (root->parent)
        root = root->parent;
    if (root->exported && window->content && window->content->buffer) {
        wlr_scene_buffer_set_buffer(window->content, NULL);
        window->pixels_pending = true;
    } else if (!root->exported) {
        schedule_pixels(window);
    }
    struct x11_window *subwindow;
    wl_list_for_each(subwindow, &window->children, sibling)
        sync_pixel_subtree(subwindow);
}

static void set_window_exported(struct x11_window *window, bool exported)
{
    if (window->exported == exported) {
        if (exported)
            wlr_scene_node_set_enabled(&window->view.tree->node, false);
        return;
    }
    window->exported = exported;
    window->export_pointer_offset_valid = false;
    wlr_scene_node_set_enabled(&window->view.tree->node, !exported && window->mapped);
    sync_pixel_subtree(window);
}

static bool publish_region(struct x11_window *window, struct x12_pixels *pixels,
                           struct wlr_box rect)
{
    window->awaiting_repaint = false;
    x12_box_extend(&window->damage, &rect);
    export_damage(window);
    if (pixels == window->pixels) {
        schedule_pixels(window);
        return true;
    }
    if (!window->content) {
        window->content = wlr_scene_buffer_create(window->view.tree, NULL);
        if (!window->content)
            return false;
    }
    window->pixels_pending = true;
    replace_window_pixels(window, pixels);
    schedule_pixels(window);
    /* Keep the drawable below every child regardless of X11 stacking changes. */
    if (window->background)
        x12_scene_stack(&window->content->node, &window->background->node, X12_ABOVE);
    return true;
}

static bool publish_pixels(struct x11_window *window, struct x12_pixels *pixels)
{
    return publish_region(window, pixels, (struct wlr_box){
        0, 0, pixels->buffer.width, pixels->buffer.height});
}

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static uint64_t monotonic_ms(void)
{
    return monotonic_ns() / 1000000;
}

/* Keep the old drawable visible until the replacement buffer is populated. */
static bool resize_window_pixels(struct x11_window *window, uint16_t width, uint16_t height,
                                 int dx, int dy, struct wlr_box *preserved)
{
    finish_upload(window);
    struct x12_pixels *old = window->pixels;
    if (!old)
        return true;

    int old_width = old->buffer.width, old_height = old->buffer.height;
    size_t old_count = (size_t)old_width * old_height;
    size_t budget = X11_MAX_BACKING_PIXELS - window->owner->server->backing_pixels + old_count;
    if (window->previous) budget += old_count;
    if (window->spare) budget += old_count;
    if ((size_t)width * height > budget)
        return false;

    int x = 0, y = 0;
    unsigned gravity = window->bit_gravity;
    if (gravity == StaticGravity) {
        x = -dx;
        y = -dy;
    } else if (gravity != ForgetGravity) {
        unsigned position = gravity - NorthWestGravity;
        x = ((int)width - old_width) * (int)(position % 3) / 2;
        y = ((int)height - old_height) * (int)(position / 3) / 2;
    }
    const struct wlr_box old_area = {x, y, old_width, old_height};
    const struct wlr_box new_area = {.width = width, .height = height};
    if (!x12_box_intersection(preserved, &old_area, &new_area))
        *preserved = (struct wlr_box){0};

    struct x12_pixels *pixels = x12_pixels_create(width, height);
    if (!pixels)
        return false;

    /* With background None the exposed pixels are undefined. Keep the
     * overlap as a preview while still sending a full Expose for ForgetGravity. */
    if (gravity == ForgetGravity && !window->background_none)
        *preserved = (struct wlr_box){0};
    /* Sample the most frequent existing color for undefined exposed pixels.
     * This avoids stretching glyphs or copying scrollbar pixels into margins. */
    uint32_t fallback = window->background_pixel;
    if (window->background_none && (preserved->width != width || preserved->height != height)) {
        uint32_t colors[64];
        unsigned counts[64] = {0}, used = 0, best = 0;
        for (unsigned row = 0; row < 8; ++row) {
            for (unsigned col = 0; col < 8; ++col) {
                int sample_y = (int)((2 * row + 1) * old_height / 16);
                int sample_x = (int)((2 * col + 1) * old_width / 16);
                uint32_t color = old->data[(size_t)sample_y * old_width + sample_x] & 0xffffffu;
                unsigned index = 0;
                while (index < used && colors[index] != color)
                    ++index;
                if (index == used)
                    colors[used++] = color;
                if (++counts[index] > counts[best])
                    best = index;
            }
        }
        fallback = colors[best];
    }
    for (unsigned row = 0; row < height; ++row) {
        uint32_t *dst = pixels->data + (size_t)row * width;
        bool keep = preserved->width && (int)row >= preserved->y &&
                    (int)row < preserved->y + preserved->height;
        unsigned start = keep ? preserved->x : width;
        unsigned end = keep ? preserved->x + preserved->width : width;
        if (window->background_none) {
            for (unsigned col = 0; col < start; ++col)
                dst[col] = fallback;
            for (unsigned col = end; col < width; ++col)
                dst[col] = fallback;
        } else {
            fill_window_background(window, dst, row, 0, start);
            fill_window_background(window, dst, row, end, width);
        }
        if (keep) {
            memcpy(dst + start, old->data + (size_t)((int)row - y) * old_width +
                   (int)start - x, (size_t)preserved->width * sizeof(*dst));
        }
    }
    if (!publish_pixels(window, pixels)) {
        x12_pixels_unref(pixels);
        return false;
    }
    window->awaiting_repaint = gravity == ForgetGravity && !window->background_none &&
        window->mapped && window->content->buffer && (window_event_mask(window) & ExposureMask);
    return true;
}

static void initialize_window_background(struct x11_window *window)
{
    if (!window->background_tile || window->pixels || window->input_only)
        return;
    struct x12_pixels *pixels = writable_window(window, true);
    if (pixels && !publish_pixels(window, pixels))
        x12_pixels_unref(pixels);
}

static struct wlr_box clipped_rectangle(struct x11_window *window, int x, int y,
                                        unsigned width, unsigned height)
{
    struct wlr_box bounds = {.width = window->width, .height = window->height};
    struct wlr_box requested = {.x = x, .y = y, .width = width, .height = height};
    struct wlr_box clipped;
    if (!x12_box_intersection(&clipped, &bounds, &requested))
        return (struct wlr_box){0};
    return clipped;
}

static bool gc_contains(const struct x11_gc *gc, int x, int y)
{
    if (!gc->clip_enabled)
        return true;
    x -= gc->clip_x;
    y -= gc->clip_y;
    if (gc->clip_mask) {
        const struct x11_pixmap *mask = gc->clip_mask;
        return x >= 0 && x < mask->width && y >= 0 && y < mask->height &&
               (mask->pixels->data[(size_t)y * mask->width + x] & 1);
    }
    for (unsigned i = 0; i < gc->clip_count; ++i) {
        const struct wlr_box *box = &gc->clip_rects[i];
        if (x >= box->x && y >= box->y &&
            x < box->x + box->width && y < box->y + box->height)
            return true;
    }
    return false;
}

static void set_clip_rectangles(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    struct x11_gc *gc = find_gc(client, get32(client, in + 4));
    if (!gc) {
        request_error(client, X_SetClipRectangles, BadGC, get32(client, in + 4));
        return;
    }
    unsigned count = (size - 12) / 8;
    if (count > 128 || in[1] > YXBanded) {
        request_error(client, X_SetClipRectangles, count > 128 ? BadAlloc : BadValue, in[1]);
        return;
    }
    gc->clip_x = (int16_t)get16(client, in + 8);
    gc->clip_y = (int16_t)get16(client, in + 10);
    gc->clip_enabled = true;
    pixmap_unref(gc->clip_mask);
    gc->clip_mask = NULL;
    gc->clip_count = count;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *rect = in + 12 + i * 8;
        gc->clip_rects[i] = (struct wlr_box){
            (int16_t)get16(client, rect), (int16_t)get16(client, rect + 2),
            get16(client, rect + 4), get16(client, rect + 6)};
    }
}

static uint32_t draw_pixel(const struct x11_gc *gc, uint32_t source, uint32_t target)
{
    uint32_t value;
    switch (gc->function) {
    case GXclear: value = 0; break;
    case GXand: value = source & target; break;
    case GXandReverse: value = source & ~target; break;
    case GXcopy: value = source; break;
    case GXandInverted: value = ~source & target; break;
    case GXnoop: value = target; break;
    case GXxor: value = source ^ target; break;
    case GXor: value = source | target; break;
    case GXnor: value = ~(source | target); break;
    case GXequiv: value = ~(source ^ target); break;
    case GXinvert: value = ~target; break;
    case GXorReverse: value = source | ~target; break;
    case GXcopyInverted: value = ~source; break;
    case GXorInverted: value = ~source | target; break;
    case GXnand: value = ~(source & target); break;
    default: value = UINT32_MAX; break;
    }
    return (value & gc->plane_mask) | (target & ~gc->plane_mask);
}

/* Depth 24 uses XRGB storage. The upper byte is padding, including in
 * direct socket uploads. GetImage applies the drawable and plane masks. */
static void copy_z24(uint32_t *dst, const uint8_t *src, size_t count)
{
    if (le32toh(1) == 1) {
        memcpy(dst, src, count * sizeof(*dst));
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        uint32_t pixel;
        memcpy(&pixel, src + i * 4, sizeof(pixel));
        dst[i] = le32toh(pixel);
    }
}

static bool direct_export(const struct x11_window *window)
{
    if (!window->exported || window->parent) return false;
    const struct x11_window *child;
    wl_list_for_each(child, &window->children, sibling)
        if (child->mapped && !child->input_only) return false;
    return true;
}

/* A full replacement, whether streamed or imported, can reuse a page
 * whose previous display transfer has completed. */
static struct x12_pixels *acquire_image_page(struct x11_window *window)
{
    struct x12_x11 *server = window->owner->server;
    struct x12_pixels *page = NULL;
    unsigned w = window->width, h = window->height;
    if (window->pixels_pending) flush_window_pixels(window);
    bool shared = direct_export(window);
    if (window->previous && !x12_pixels_writable(window->previous)) {
        if (shared)
            drop_previous(window); /* Return the drawable reference to the export pool. */
        else
            x12_fbdev_recycle(server->compositor->direct);
    }
    size_t count = (size_t)w * h;
    bool available = count <= X11_MAX_BACKING_PIXELS - server->backing_pixels;
    if (shared && available)
        page = x12_export_acquire_page(server->export, window->id, w, h);
    if (!page && window->previous && x12_pixels_writable(window->previous)) {
        page = window->previous;
        window->previous = NULL;
        return page;
    }
    if (!page && window->spare && x12_pixels_writable(window->spare)) {
        page = window->spare;
        window->spare = NULL;
        return page;
    }
    if (!page && available)
        page = x12_pixels_create(w, h);
    if (page) server->backing_pixels += count;
    return page;
}

static void publish_image_page(struct x11_window *window, struct x12_pixels *page)
{
    unsigned width = window->width, height = window->height;
    struct wlr_box rect = {0, 0, width, height};
    /* A display transfer can outlive the next upload. Keep one such
     * page in the backing budget so its Vulkan import can be reused. */
    if (window->previous && !window->spare && !window->exported &&
        window->previous->private_mapping && window->owner->server->compositor->direct) {
        window->spare = window->previous;
        window->previous = NULL;
    }
    drop_page(window, &window->previous);
    window->upload_rows = window->observed_rows = 0;
    window->previous = window->pixels;
    window->pixels = page;
    window->pixels_pending = true;
    if (direct_export(window) && x12_export_frame(window->owner->server->export, window->id,
            width, height, window->export_generation + 1)) {
        window->export_generation++;
        window->awaiting_repaint = false;
        window->damage = rect;
        return;
    }
    publish_region(window, window->pixels, rect);
}

/* Reserve an idle page for a whole-window ZPixmap. No window or GC
 * pointer survives a short read. put_image validates the current drawable
 * and clipping again once the request is complete. */
static void begin_image(struct x11_client *client, size_t size)
{
    /* The fallback raster path must still see little-endian wire pixels
     * if the drawable changes during receipt. */
    if (le32toh(1) != 1) return;
    const uint8_t *in = client->input + 4;
    unsigned w = get16(client, in + 12), h = get16(client, in + 14);
    if (in[20] || in[21] != 24 || get32(client, in + 16) ||
        (uint64_t)w * h * 4 != size - X11_BIG_IMAGE_HEADER) return;
    struct x11_window *window = find_window(client->server, get32(client, in + 4));
    if (!window || !window->pixels || window->width != w || window->height != h ||
        window->upload_rows) return;
    struct x11_gc *gc = find_gc(client, get32(client, in + 8));
    if (!gc || gc->clip_enabled || gc->function != GXcopy ||
        (gc->plane_mask & 0xffffffu) != 0xffffffu) return;

    client->incoming = acquire_image_page(window);
}

static void put_image(struct x11_client *client, size_t size, struct x11_segment *segment)
{
    const uint8_t *in = client->input;
    uint8_t opcode = in[0];
    uint32_t drawable = get32(client, in + 4), gc_id = get32(client, in + 8);
    struct x11_window *window = find_window(client->server, drawable);
    struct x11_pixmap *pixmap = find_pixmap(client->server, drawable);
    struct x11_gc *gc = find_gc(client, gc_id);
    if ((!window && !pixmap) || !gc) {
        request_error(client, opcode, gc ? BadDrawable : BadGC,
                      gc ? drawable : gc_id);
        return;
    }
    unsigned depth = pixmap ? pixmap->depth : 24;
    uint8_t format = segment ? in[29] : in[1];
    unsigned image_depth = segment ? in[28] : in[21];
    bool bitmap = format == XYBitmap || (depth == 1 && (format == ZPixmap || format == XYPixmap));
    unsigned left_pad = segment ? 0 : in[20];
    if ((bitmap && (image_depth != 1 || left_pad >= 32)) ||
        (!bitmap && (format != ZPixmap || left_pad || image_depth != depth))) {
        request_error(client, opcode, BadMatch, drawable);
        return;
    }
    unsigned total_width = get16(client, in + 12), total_height = get16(client, in + 14);
    unsigned width = total_width, height = total_height;
    size_t stride = bitmap ? ((width + left_pad + 31) / 32) * 4 : depth == 8 ? padded(width) : width * 4;
    int x = (int16_t)get16(client, in + 16), y = (int16_t)get16(client, in + 18);
    const uint8_t *data = client->incoming ? (const uint8_t *)client->incoming->data : in + 24;
    if (segment) {
        unsigned sx = get16(client, in + 16), sy = get16(client, in + 18);
        width = get16(client, in + 20);
        height = get16(client, in + 22);
        x = (int16_t)get16(client, in + 24);
        y = (int16_t)get16(client, in + 26);
        uint32_t offset = get32(client, in + 36);
        if ((offset & 3) || offset > segment->bytes ||
            (uint64_t)stride * total_height > segment->bytes - offset ||
            sx + width > total_width || sy + height > total_height || in[30] > 1) {
            request_error(client, opcode, BadValue, offset);
            return;
        }
        data = segment->data + offset;
        if (width && height) {
            data += sy * stride;
            if (bitmap) left_pad = sx;
            else data += sx * (depth == 8 ? 1 : 4);
        }
    } else if (!width || !height || (uint64_t)stride * height != size - 24) {
        request_error(client, opcode, BadLength, 0);
        return;
    }
    unsigned dest_width = pixmap ? pixmap->width : window->width;
    struct wlr_box bounds = {.width = dest_width, .height = pixmap ? pixmap->height : window->height};
    struct wlr_box requested = {.x = x, .y = y, .width = width, .height = height};
    struct wlr_box rect;
    if (!x12_box_intersection(&rect, &bounds, &requested))
        goto complete;

    /* A rectangular GC clip applies to the whole upload. Intersect once,
     * rather than testing every pixel against every clip rectangle. */
    bool rectangles = gc->clip_enabled && !gc->clip_mask;
    if (rectangles && gc->clip_count == 0) goto complete;
    bool simple = !gc->clip_enabled;
    if (rectangles && gc->clip_count == 1) {
        struct wlr_box clip = gc->clip_rects[0];
        clip.x += gc->clip_x;
        clip.y += gc->clip_y;
        if (!x12_box_intersection(&rect, &rect, &clip)) goto complete;
        simple = true;
    }
    bool copy_rgb = depth == 24 && !bitmap && gc->function == GXcopy && (simple || rectangles) &&
        (gc->plane_mask & 0xffffffu) == 0xffffffu;
    bool overwrite = copy_rgb && simple && rect.width == bounds.width &&
                     rect.height == bounds.height;
    if (client->incoming && window && window->pixels && overwrite &&
        width == dest_width && height == window->height) {
        publish_image_page(window, client->incoming);
        client->incoming = NULL;
        return;
    }
    struct x12_pixels *pixels = NULL;
    if (window && simple && copy_rgb && !segment && rect.width == bounds.width &&
        (size_t)window->width * window->height > (X11_MAX_REQUEST - 24) / 4) {
        /* Publish the completed image before recycling its predecessor,
         * even when a new frame starts before the next refresh. */
        if (!rect.y && window->pixels_pending && !window->upload_rows &&
            window->damage.width == window->width && window->damage.height == window->height)
            flush_window_pixels(window);
        pixels = upload_rows(window, &rect);
    }
    if (window && !pixels) pixels = writable_window(window, !overwrite);
    uint32_t *target = pixmap ? writable_pixmap(pixmap, !overwrite) :
                               pixels ? pixels->data : NULL;
    if (!target) {
        request_error(client, opcode, BadAlloc, 0);
        return;
    }
    if (copy_rgb) {
        /* Overlapping clip rectangles are harmless for GXcopy. */
        for (unsigned i = 0; i < (simple ? 1u : gc->clip_count); ++i) {
            struct wlr_box part = rect;
            if (!simple) {
                struct wlr_box clip = gc->clip_rects[i];
                clip.x += gc->clip_x;
                clip.y += gc->clip_y;
                if (!x12_box_intersection(&part, &rect, &clip)) continue;
            }
            const uint8_t *src = data + stride * (part.y - y) + (size_t)(part.x - x) * 4;
            uint32_t *dst = target + (size_t)part.y * dest_width + part.x;
            if (part.width == (int)dest_width && stride == (size_t)part.width * 4) {
                copy_z24(dst, src, (size_t)part.width * part.height);
            } else {
                for (int row = 0; row < part.height; ++row)
                    copy_z24(dst + (size_t)row * dest_width, src + stride * row, part.width);
            }
        }
    } else {
        for (int row = rect.y; row < rect.y + rect.height; ++row) {
            const uint8_t *src = data + stride * (row - y);
            uint32_t *dst = target + (size_t)row * dest_width;
            for (int col = rect.x; col < rect.x + rect.width; ++col) {
                unsigned index = col - x;
                uint32_t source;
                if (bitmap) {
                    unsigned bit = index + left_pad;
                    bool set = src[bit / 8] & (1u << (bit % 8));
                    source = format == XYBitmap ? (set ? gc->foreground : gc->background) : set;
                } else {
                    if (depth == 8) source = src[index];
                    else {
                        memcpy(&source, src + index * 4, 4);
                        source = le32toh(source);
                    }
                }
                if (!gc_contains(gc, col, row)) continue;
                dst[col] = draw_pixel(gc, source, dst[col]) & drawable_mask(depth);
            }
        }
    }
    if (pixels && !publish_region(window, pixels, rect)) {
        x12_pixels_unref(pixels);
        request_error(client, opcode, BadAlloc, 0);
        return;
    }
complete:
    if (segment && in[30]) {
        uint8_t *event = queue_event(client, X11_SHM_EVENT);
        if (!event) return;
        put32(client, event + 4, drawable);
        put16(client, event + 8, X_ShmPutImage);
        event[10] = X11_SHM;
        put32(client, event + 12, segment->id);
        put32(client, event + 16, get32(client, in + 36));
    }
}

struct x11_raster_target {
    struct x11_window *window;
    struct x11_pixmap *pixmap;
    uint16_t width, height;
    uint8_t depth;
};

static struct x11_raster_target raster_target(struct x12_x11 *server, uint32_t id)
{
    struct x11_window *window = find_window(server, id);
    if (window && !window->input_only)
        return (struct x11_raster_target){.window = window, .width = window->width,
            .height = window->height, .depth = 24};
    struct x11_pixmap *pixmap = find_pixmap(server, id);
    if (pixmap)
        return (struct x11_raster_target){.pixmap = pixmap, .width = pixmap->width,
            .height = pixmap->height, .depth = pixmap->depth};
    return (struct x11_raster_target){0};
}

static const uint32_t *target_data(struct x11_raster_target target)
{
    if (target.pixmap)
        return target.pixmap->pixels->data;
    finish_upload(target.window);
    return target.window->pixels ? target.window->pixels->data : NULL;
}

static uint32_t *target_begin(struct x11_raster_target target, struct x12_pixels **pixels,
                              bool preserve)
{
    *pixels = target.window ? writable_window(target.window, preserve) : NULL;
    return target.pixmap ? writable_pixmap(target.pixmap, preserve) : *pixels ? (*pixels)->data : NULL;
}

static void target_finish_region(struct x11_client *client, uint8_t opcode,
                                 struct x11_window *window, struct x12_pixels *pixels,
                                 struct wlr_box damage)
{
    if (pixels && !publish_region(window, pixels, damage)) {
        x12_pixels_unref(pixels);
        request_error(client, opcode, BadAlloc, 0);
    }
}

static void target_finish(struct x11_client *client, uint8_t opcode,
                          struct x11_raster_target target, struct x12_pixels *pixels)
{
    target_finish_region(client, opcode, target.window, pixels,
                         (struct wlr_box){0, 0, target.width, target.height});
}

static void fill_rectangles(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t drawable = get32(client, in + 4);
    uint32_t gc_id = get32(client, in + 8);
    struct x11_raster_target target = raster_target(client->server, drawable);
    struct x11_gc *gc = find_gc(client, gc_id);
    if (!target.depth || !gc) {
        request_error(client, X_PolyFillRectangle, target.depth ? BadGC : BadDrawable,
                      target.depth ? gc_id : drawable);
        return;
    }
    if (size == 12)
        return;

    const struct wlr_box bounds = {.width = target.width, .height = target.height};
    uint32_t depth_mask = drawable_mask(target.depth);
    bool solid_copy = gc->fill_style == FillSolid && gc->function == GXcopy &&
                      (gc->plane_mask & depth_mask) == depth_mask && !gc->clip_enabled;
    struct wlr_box damage = {0};
    bool overwrite = false;
    size_t remaining = X11_MAX_DRAW_PIXELS;
    for (size_t offset = 12; offset < size; offset += 8) {
        struct wlr_box requested = {
            .x = (int16_t)get16(client, in + offset),
            .y = (int16_t)get16(client, in + offset + 2),
            .width = get16(client, in + offset + 4),
            .height = get16(client, in + offset + 6),
        };
        struct wlr_box rect;
        if (!x12_box_intersection(&rect, &bounds, &requested))
            continue;
        size_t area = (size_t)rect.width * rect.height;
        if (area > remaining) {
            request_error(client, X_PolyFillRectangle, BadAlloc, 0);
            return;
        }
        remaining -= area;
        x12_box_extend(&damage, &rect);
        if (solid_copy && rect.width == bounds.width && rect.height == bounds.height)
            overwrite = true;
    }

    if (x12_box_empty(&damage)) return;

    /* A full solid fill supersedes all previous contents. */
    struct x12_pixels *pixels;
    uint32_t *data = target_begin(target, &pixels, !overwrite);
    if (!data) {
        request_error(client, X_PolyFillRectangle, BadAlloc, 0);
        return;
    }
    for (size_t offset = 12; offset < size; offset += 8) {
        struct wlr_box requested = {
            .x = (int16_t)get16(client, in + offset),
            .y = (int16_t)get16(client, in + offset + 2),
            .width = get16(client, in + offset + 4),
            .height = get16(client, in + offset + 6),
        };
        struct wlr_box rect;
        if (!x12_box_intersection(&rect, &bounds, &requested))
            continue;
        if (solid_copy) {
            uint32_t color = gc->foreground & depth_mask;
            uint32_t *row = data + (size_t)rect.y * target.width + rect.x;
            if (rect.width == target.width) {
                fill_span(row, (size_t)rect.width * rect.height, color);
            } else {
                for (int y = 0; y < rect.height; ++y)
                    fill_span(row + (size_t)y * target.width, rect.width, color);
            }
            continue;
        }
        for (int y = rect.y; y < rect.y + rect.height; ++y) {
            uint32_t *row = data + (size_t)y * target.width + rect.x;
            for (int x = 0; x < rect.width; ++x) {
                uint32_t color = gc->foreground;
                struct x11_pixmap *pattern = gc->fill_style == FillTiled ? gc->tile : gc->stipple;
                if (pattern && gc->fill_style != FillSolid) {
                    int pattern_x = (rect.x + x - gc->tile_x) % pattern->width;
                    int pattern_y = (y - gc->tile_y) % pattern->height;
                    if (pattern_x < 0)
                        pattern_x += pattern->width;
                    if (pattern_y < 0)
                        pattern_y += pattern->height;
                    uint32_t value = pattern->pixels->data[(size_t)pattern_y * pattern->width + pattern_x];
                    if (gc->fill_style == FillTiled)
                        color = value;
                    else if (!value && gc->fill_style == FillStippled)
                        continue;
                    else if (!value)
                        color = gc->background;
                }
                if (!gc_contains(gc, rect.x + x, y)) continue;
                row[x] = draw_pixel(gc, color, row[x]) & drawable_mask(target.depth);
            }
        }
    }

    target_finish_region(client, X_PolyFillRectangle, target.window, pixels, damage);
}

static void outline_rectangles(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4), gc_id = get32(client, in + 8);
    struct x11_raster_target target = raster_target(client->server, id);
    struct x11_gc *gc = find_gc(client, gc_id);
    bool root = id == X11_ROOT;
    if (root)
        target = (struct x11_raster_target){.width = client->server->width,
            .height = client->server->height, .depth = 24};
    if (!target.depth || !gc) {
        request_error(client, X_PolyRectangle, target.depth ? BadGC : BadDrawable,
                      target.depth ? gc_id : id);
        return;
    }
    if (size == 12)
        return;
    const struct wlr_box bounds = {.width = target.width, .height = target.height};
    int line = gc->line_width ? gc->line_width : 1;
    /* Bound actual edge work before drawing. An area-times-count limit
     * rejects even small groups of outlines on a 4K root. */
    uint64_t work = 0;
    for (size_t offset = 12; offset < size; offset += 8) {
        uint64_t width = get16(client, in + offset + 4) + line;
        uint64_t height = get16(client, in + offset + 6) + line;
        work += width * height;
        if (width > 2u * line && height > 2u * line)
            work -= (width - 2u * line) * (height - 2u * line);
    }
    if (work > X11_MAX_DRAW_PIXELS ||
        (root && (uint64_t)target.width * target.height > X11_MAX_DRAW_PIXELS)) {
        request_error(client, X_PolyRectangle, BadAlloc, 0);
        return;
    }
    struct x12_pixels *pixels = NULL;
    struct x11_outline *o = &client->server->outline;
    uint32_t *dest = root ? (begin_outline(client) ? o->pixels->data : NULL) :
                            target_begin(target, &pixels, true);
    if (!dest) {
        request_error(client, X_PolyRectangle, BadAlloc, 0);
        return;
    }
    uint32_t depth_mask = drawable_mask(target.depth);
    for (size_t offset = 12; offset < size; offset += 8) {
        int x = (int16_t)get16(client, in + offset) - line / 2;
        int y = (int16_t)get16(client, in + offset + 2) - line / 2;
        int width = get16(client, in + offset + 4) + line;
        int height = get16(client, in + offset + 6) + line;
        struct wlr_box outer = {x, y, width, height}, clipped;
        if (!x12_box_intersection(&clipped, &outer, &bounds))
            continue;
        for (int row = clipped.y; row < clipped.y + clipped.height; ++row) {
            for (int col = clipped.x; col < clipped.x + clipped.width; ++col) {
                if (col >= x + line && col < x + width - line &&
                        row >= y + line && row < y + height - line) {
                    col = x + width - line - 1;
                    continue;
                }
                if (gc_contains(gc, col, row)) {
                    uint32_t *pixel = dest + (size_t)row * target.width + col;
                    if (root) {
                        uint32_t base = o->base[pixel - dest] & depth_mask;
                        uint32_t value = draw_pixel(gc, gc->foreground, *pixel ? *pixel : base) & depth_mask;
                        o->visible -= *pixel != 0;
                        *pixel = value == base ? 0 : 0xff000000u | value;
                        o->visible += *pixel != 0;
                    } else {
                        *pixel = draw_pixel(gc, gc->foreground, *pixel) & depth_mask;
                    }
                }
            }
        }
    }
    if (!root)
        target_finish(client, X_PolyRectangle, target, pixels);
}

static bool reserve_reply(struct x11_client *client, size_t bytes)
{
    if (bytes <= client->output_capacity - 32)
        return true;
    /* Leave room for asynchronous events while sending a large reply. */
    size_t capacity = 32 + bytes + 65536;
    if (capacity > 128 * 1024 * 1024 - client->server->reply_bytes)
        return false;
    uint8_t *output = malloc(capacity);
    if (!output)
        return false;
    client->output = output;
    client->output_capacity = capacity;
    client->server->reply_bytes += capacity;
    return true;
}

static void get_image(struct x11_client *client, struct x11_segment *segment)
{
    const uint8_t *in = client->input;
    uint8_t format = segment ? in[20] : in[1];
    uint32_t id = get32(client, in + 4);
    struct x11_raster_target target = raster_target(client->server, id);
    bool root = id == X11_ROOT;
    if (root)
        target = (struct x11_raster_target){.width = client->server->width, .height = client->server->height, .depth = 24};
    int x = (int16_t)get16(client, in + 8), y = (int16_t)get16(client, in + 10);
    unsigned width = get16(client, in + 12), height = get16(client, in + 14);
    if (!target.depth) {
        request_error(client, in[0], BadDrawable, id);
        return;
    }
    bool bitmap = target.depth == 1 && (format == ZPixmap || format == XYPixmap);
    if ((!bitmap && format != ZPixmap) || x < 0 || y < 0 ||
        !width || !height || x + width > target.width || y + height > target.height) {
        request_error(client, in[0], BadMatch, id);
        return;
    }
    bool include_plane = get32(client, in + 16) & 1;
    size_t stride = bitmap ? ((size_t)width + 31) / 32 * 4 : target.depth == 8 ? padded(width) : (size_t)width * 4;
    size_t bytes = (format == XYPixmap && !include_plane) ? 0 : stride * height;
    size_t count = (size_t)width * height;
    if (count > X11_MAX_DRAW_PIXELS || (!segment && !reserve_reply(client, bytes))) {
        request_error(client, in[0], BadAlloc, 0);
        return;
    }
    uint32_t offset = segment ? get32(client, in + 28) : 0;
    if (segment && (segment->read_only || (offset & 3) || offset > segment->bytes ||
                    bytes > segment->bytes - offset)) {
        request_error(client, in[0], segment->read_only ? BadAccess : BadValue, offset);
        return;
    }
    uint8_t *out = packet(client, 1);
    out[1] = target.depth;
    if (root || target.window)
        put32(client, out + 8, target.window && target.window->visual ? target.window->visual : X11_VISUAL);
    if (segment)
        put32(client, out + 12, bytes);
    else {
        put32(client, out + 4, bytes / 4);
        client->output_size += bytes;
    }
    uint8_t *image = segment ? segment->data + offset : out + 32;
    if (bitmap) {
        memset(image, 0, bytes);
        if (bytes && include_plane) {
            const uint32_t *pixels = target_data(target);
            for (unsigned row = 0; row < height; ++row)
                for (unsigned col = 0; col < width; ++col)
                    if (pixels[(size_t)(y + row) * target.width + x + col] & 1)
                        image[row * stride + col / 8] |= 1u << (col % 8);
        }
        return;
    }
    uint32_t plane_mask = get32(client, in + 16) & drawable_mask(target.depth);
    if (target.depth == 8) {
        const uint32_t *data = target_data(target);
        memset(image, 0, bytes);
        for (unsigned row = 0; row < height; row++)
            for (unsigned col = 0; col < width; col++)
                image[row * stride + col] = data[(size_t)(y + row) * target.width + x + col] & plane_mask;
        return;
    }
    uint32_t *capture = root ? x12_output_capture(client->server->compositor,
        (struct wlr_box){x, y, width, height}) : NULL;
    if (root && !capture) {
        request_error(client, in[0], BadAlloc, 0);
        return;
    }
    const uint32_t *pixels = root ? capture : target_data(target);
    uint32_t background = target.window ? target.window->background_pixel : 0;
    if (pixels) {
        for (unsigned row = 0; row < height; ++row) {
            const uint32_t *restrict source = root ? pixels + (size_t)row * width :
                pixels + (size_t)(y + row) * target.width + x;
            uint8_t *restrict destination = image + (size_t)row * width * 4;
            for (unsigned col = 0; col < width; ++col) {
                uint32_t pixel = htole32(source[col] & plane_mask);
                memcpy(destination + (size_t)col * 4, &pixel, sizeof(pixel));
            }
        }
    } else {
        uint32_t pixel = htole32(background & plane_mask);
        for (size_t i = 0; i < count; ++i)
            memcpy(image + i * 4, &pixel, sizeof(pixel));
    }
    free(capture);
}

static void copy_area(struct x11_client *client, uint8_t opcode)
{
    const uint8_t *in = client->input;
    uint32_t src_id = get32(client, in + 4), dst_id = get32(client, in + 8);
    uint32_t gc_id = get32(client, in + 12);
    bool root = src_id == X11_ROOT;
    struct x11_raster_target src = root ? (struct x11_raster_target){
        .width = client->server->width, .height = client->server->height, .depth = 24
    } : raster_target(client->server, src_id);
    struct x11_raster_target dst = raster_target(client->server, dst_id);
    struct x11_gc *gc = find_gc(client, gc_id);
    if (!src.depth || !dst.depth) {
        request_error(client, opcode, BadDrawable, src.depth ? dst_id : src_id);
        return;
    }
    if (!gc) {
        request_error(client, opcode, BadGC, gc_id);
        return;
    }
    uint32_t plane = opcode == X_CopyPlane ? get32(client, in + 28) : 0;
    if (opcode == X_CopyPlane && (!plane || (plane & (plane - 1)) ||
                                    plane > drawable_mask(src.depth))) {
        request_error(client, opcode, BadValue, plane);
        return;
    }
    if (opcode == X_CopyArea && src.depth != dst.depth) {
        request_error(client, opcode, BadMatch, dst_id);
        return;
    }
    int sx = (int16_t)get16(client, in + 16), sy = (int16_t)get16(client, in + 18);
    int dx = (int16_t)get16(client, in + 20), dy = (int16_t)get16(client, in + 22);
    struct wlr_box requested = {.x = dx, .y = dy, .width = get16(client, in + 24),
                                .height = get16(client, in + 26)};
    struct wlr_box dst_bounds = {.width = dst.width, .height = dst.height};
    struct wlr_box src_bounds = {.x = dx - sx, .y = dy - sy,
                                 .width = src.width, .height = src.height};
    /* Determine the destination pixels whose source is unavailable. A copy
     * from an old-sized drawable can extend past its new bounds after resize. */
    pixman_region32_t missing, available;
    pixman_region32_init_rect(&missing, requested.x, requested.y,
                             requested.width, requested.height);
    pixman_region32_intersect_rect(&missing, &missing, 0, 0, dst.width, dst.height);
    if (gc->clip_enabled && !gc->clip_mask) {
        pixman_region32_t clip;
        pixman_region32_init(&clip);
        for (unsigned i = 0; i < gc->clip_count; ++i) {
            const struct wlr_box *box = &gc->clip_rects[i];
            pixman_region32_union_rect(&clip, &clip, box->x + gc->clip_x,
                box->y + gc->clip_y, box->width, box->height);
        }
        pixman_region32_intersect(&missing, &missing, &clip);
        pixman_region32_fini(&clip);
    }
    pixman_region32_init_rect(&available, src_bounds.x, src_bounds.y,
                             src_bounds.width, src_bounds.height);
    pixman_region32_subtract(&missing, &missing, &available);
    pixman_region32_fini(&available);
    if (gc->clip_mask && pixman_region32_not_empty(&missing)) {
        const struct x11_pixmap *mask = gc->clip_mask;
        pixman_region32_intersect_rect(&missing, &missing, gc->clip_x, gc->clip_y,
                                      mask->width, mask->height);
        int count;
        const pixman_box32_t *rects = pixman_region32_rectangles(&missing, &count);
        pixman_region32_t clipped;
        pixman_region32_init(&clipped);
        for (int i = 0; i < count; ++i) {
            const pixman_box32_t *box = &rects[i];
            for (int y = box->y1; y < box->y2; ++y) {
                int x = box->x1;
                while (x < box->x2) {
                    while (x < box->x2 && !gc_contains(gc, x, y))
                        ++x;
                    int start = x;
                    while (x < box->x2 && gc_contains(gc, x, y))
                        ++x;
                    if (start < x)
                        pixman_region32_union_rect(&clipped, &clipped, start, y, x - start, 1);
                }
            }
        }
        pixman_region32_copy(&missing, &clipped);
        pixman_region32_fini(&clipped);
    }
    int missing_count;
    const pixman_box32_t *boxes = pixman_region32_rectangles(&missing, &missing_count);

    struct wlr_box rect;
    bool has_copy = x12_box_intersection(&rect, &requested, &dst_bounds) &&
                    x12_box_intersection(&rect, &rect, &src_bounds);
    bool clear_missing = missing_count && dst.window && !dst.window->background_none;
    if (has_copy || clear_missing) {
        uint32_t *capture = NULL;
        if (root && has_copy) {
            capture = x12_output_capture(client->server->compositor, (struct wlr_box){
                rect.x - dx + sx, rect.y - dy + sy, rect.width, rect.height});
            if (!capture) {
                pixman_region32_fini(&missing);
                request_error(client, opcode, BadAlloc, 0);
                return;
            }
        }
        uint32_t mask = drawable_mask(dst.depth);
        bool plain = has_copy && !plane && !gc->clip_enabled &&
                     gc->function == GXcopy && (gc->plane_mask & mask) == mask;
        bool full = plain && dst.window && rect.width == dst.width &&
                    rect.height == dst.height;
        /* A full pixmap blit is a snapshot. Share storage until either
         * drawable is written, including writes before the next frame. */
        if (full && src.pixmap && src.pixmap->dma_fd < 0 &&
            src.width == dst.width && src.height == dst.height) {
            struct x12_pixels *shared = src.pixmap->pixels;
            if (shared != dst.window->pixels) {
                if (!dst.window->pixels && (size_t)dst.width * dst.height >
                        X11_MAX_BACKING_PIXELS - client->server->backing_pixels) {
                    pixman_region32_fini(&missing);
                    request_error(client, opcode, BadAlloc, 0);
                    return;
                }
                if (!publish_pixels(dst.window, x12_pixels_ref(shared))) {
                    x12_pixels_unref(shared);
                    pixman_region32_fini(&missing);
                    request_error(client, opcode, BadAlloc, 0);
                    return;
                }
            }
            goto exposures;
        }
        struct x12_pixels *pixels;
        uint32_t *dest = target_begin(dst, &pixels, !full);
        if (!dest) {
            free(capture);
            pixman_region32_fini(&missing);
            request_error(client, opcode, BadAlloc, 0);
            return;
        }
        const uint32_t *source = root ? NULL : target_data(src);
        uint32_t background = src.window ? src.window->background_pixel : 0;
        /* Traverse overlapping copies in the correct direction. */
        bool overlap = (src.window && src.window == dst.window) ||
                       (src.pixmap && src.pixmap == dst.pixmap);
        if (plain && source) {
            /* Equal-depth GXcopy preserves the stored pixel representation.
             * memmove handles horizontal overlap, row order handles vertical. */
            for (int r = 0; r < rect.height; ++r) {
                int y = rect.y + (overlap && dy > sy ? rect.height - 1 - r : r);
                memmove(dest + (size_t)y * dst.width + rect.x,
                        source + (size_t)(y - dy + sy) * src.width + (rect.x - dx + sx),
                        (size_t)rect.width * sizeof(*dest));
            }
        } else if (has_copy) {
            for (int r = 0; r < rect.height; ++r) {
                int y = rect.y + (overlap && dy > sy ? rect.height - 1 - r : r);
                for (int c = 0; c < rect.width; ++c) {
                    int x = rect.x + (overlap && dx > sx ? rect.width - 1 - c : c);
                    unsigned src_x = x - dx + sx, src_y = y - dy + sy;
                    uint32_t value = capture ? capture[(size_t)r * rect.width + c] :
                                     source ? source[(size_t)src_y * src.width + src_x] : background;
                    if (plane)
                        value = value & plane ? gc->foreground : gc->background;
                    uint32_t *pixel = dest + (size_t)y * dst.width + x;
                    if (!gc_contains(gc, x, y)) continue;
                    *pixel = draw_pixel(gc, value, *pixel) & (drawable_mask(dst.depth));
                }
            }
        }
        free(capture);
        /* X11 paints unavailable source areas with the destination window's
         * background, even if the GC disabled GraphicsExpose events. */
        if (clear_missing) {
            for (int i = 0; i < missing_count; ++i) {
                for (int y = boxes[i].y1; y < boxes[i].y2; ++y)
                    fill_window_background(dst.window, dest + (size_t)y * dst.width,
                                           y, boxes[i].x1, boxes[i].x2);
            }
        }
        if (has_copy && !clear_missing)
            target_finish_region(client, opcode, dst.window, pixels, rect);
        else
            target_finish(client, opcode, dst, pixels);
    }
exposures:
    if (gc->graphics_exposures) {
        for (int i = 0; i < missing_count; ++i) {
            uint8_t *out = queue_event(client, GraphicsExpose);
            if (!out)
                break;
            put32(client, out + 4, dst_id);
            put16(client, out + 8, boxes[i].x1);
            put16(client, out + 10, boxes[i].y1);
            put16(client, out + 12, boxes[i].x2 - boxes[i].x1);
            put16(client, out + 14, boxes[i].y2 - boxes[i].y1);
            put16(client, out + 18, missing_count - i - 1);
            out[20] = opcode;
        }
        if (!missing_count) {
            uint8_t *out = queue_event(client, NoExpose);
            if (out) {
                put32(client, out + 4, dst_id);
                out[10] = opcode;
            }
        }
    }
    pixman_region32_fini(&missing);
}

/* Root pixels sit below the desktop layers. Pointer events on empty
 * space still use the normal X11 root input path. */
static bool root_accepts_input(struct wlr_scene_buffer *buffer, double *x, double *y)
{
    (void)buffer;
    (void)x;
    (void)y;
    return false;
}

static bool paint_root(struct x12_x11 *server, struct wlr_box area)
{
    struct x11_window *root = server->root_grab_window;
    struct x11_pixmap *tile = root->background_tile;
    if (root->background_none || x12_box_empty(&area)) return true;
    bool full = area.width == server->width && area.height == server->height;
    struct x12_pixels *image;
    if (full && tile && tile->width == server->width && tile->height == server->height) {
        /* Pixmap writes use copy-on-write while the scene holds the image. */
        image = x12_pixels_ref(tile->pixels);
    } else {
        if ((size_t)server->width * server->height > X11_MAX_BACKING_PIXELS) return false;
        image = x12_pixels_create(server->width, server->height);
        if (!image) return false;
        const struct x12_pixels *old = root->pixels;
        if (!full && old && old->buffer.width == server->width && old->buffer.height == server->height)
            memcpy(image->data, old->data, (size_t)server->width * server->height * 4);
        for (int y = area.y; y < area.y + area.height; y++)
            fill_window_background(root, image->data + (size_t)y * server->width,
                                   y, area.x, area.x + area.width);
    }
    if (!root->content) {
        root->content = wlr_scene_buffer_create(server->compositor->layers[0], &image->buffer);
        if (!root->content) {
            x12_pixels_unref(image);
            return false;
        }
        root->content->point_accepts_input = root_accepts_input;
        struct wlr_box bounds;
        x12_layout_box(&server->compositor->layout, NULL, &bounds);
        wlr_scene_node_set_position(&root->content->node, bounds.x, bounds.y);
        x12_scene_stack(&root->content->node, NULL, X12_BELOW);
    } else {
        wlr_scene_buffer_set_buffer(root->content, &image->buffer);
    }
    if (root->pixels) x12_pixels_unref(root->pixels);
    root->pixels = image;
    return true;
}

static void clear_area(struct x11_client *client)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4);
    struct x11_window *window = id == X11_ROOT ? client->server->root_grab_window :
        find_window(client->server, id);
    if (!window) {
        request_error(client, X_ClearArea, BadWindow, id);
        return;
    }
    if (in[1] > 1) {
        request_error(client, X_ClearArea, BadValue, in[1]);
        return;
    }
    int x = (int16_t)get16(client, in + 8), y = (int16_t)get16(client, in + 10);
    int width = get16(client, in + 12), height = get16(client, in + 14);
    if (!width)
        width = window->width - x;
    if (!height)
        height = window->height - y;
    if (width <= 0 || height <= 0)
        return;
    struct wlr_box rect = clipped_rectangle(window, x, y, width, height);
    if (id == X11_ROOT) {
        if (!paint_root(client->server, rect)) {
            request_error(client, X_ClearArea, BadAlloc, id);
            return;
        }
    } else if (!window->input_only && !window->background_none &&
        (window->pixels || window->background_tile) && rect.width && rect.height) {
        struct x12_pixels *pixels = writable_window(window, true);
        if (!pixels) {
            request_error(client, X_ClearArea, BadAlloc, 0);
            return;
        }
        for (int row = rect.y; row < rect.y + rect.height; ++row)
            fill_window_background(window, pixels->data + (size_t)row * window->width,
                                   row, rect.x, rect.x + rect.width);
        target_finish_region(client, X_ClearArea, window, pixels, rect);
    }
    if (in[1] && window->mapped && rect.width && rect.height) {
        pixman_region32_t damage;
        pixman_region32_init_rect(&damage, rect.x, rect.y, rect.width, rect.height);
        expose_region(window, &damage);
        pixman_region32_fini(&damage);
    }
}

static void draw_point(struct x11_raster_target target, const struct x11_gc *gc,
                       uint32_t *dest, int x, int y)
{
    if (x < 0 || x >= target.width || y < 0 || y >= target.height ||
        !gc_contains(gc, x, y))
        return;
    uint32_t *pixel = dest + (size_t)y * target.width + x;
    *pixel = draw_pixel(gc, gc->foreground, *pixel) &
        drawable_mask(target.depth);
}

struct polygon_crossing {
    int x, direction;
};

static int compare_crossings(const void *a, const void *b)
{
    const struct polygon_crossing *left = a, *right = b;
    return (left->x > right->x) - (left->x < right->x);
}

/* Include the upper endpoint of each edge and exclude the lower endpoint
 * so two edges meeting at a vertex do not count the same crossing twice. */
static void fill_polygon(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4), gc_id = get32(client, in + 8);
    struct x11_raster_target target = raster_target(client->server, id);
    struct x11_gc *gc = find_gc(client, gc_id);
    if (!target.depth || !gc) {
        request_error(client, X_FillPoly, target.depth ? BadGC : BadDrawable,
                      target.depth ? gc_id : id);
        return;
    }
    if (in[12] > Convex || in[13] > CoordModePrevious) {
        request_error(client, X_FillPoly, BadValue, in[12] > Convex ? in[12] : in[13]);
        return;
    }
    size_t count = (size - 16) / 4;
    if (count < 3)
        return;
    struct point { int x, y; } *points = calloc(count, sizeof(*points));
    struct polygon_crossing *edges = calloc(count, sizeof(*edges));
    if (!points || !edges)
        goto fail;
    int top = target.height, bottom = 0;
    for (size_t i = 0; i < count; ++i) {
        int x = (int16_t)get16(client, in + 16 + 4 * i);
        int y = (int16_t)get16(client, in + 18 + 4 * i);
        if (i && in[13] == CoordModePrevious) {
            x += points[i - 1].x;
            y += points[i - 1].y;
        }
        points[i] = (struct point){x, y};
        if (y < top) top = y;
        if (y > bottom) bottom = y;
    }
    if (top < 0) top = 0;
    if (bottom > target.height) bottom = target.height;
    if (bottom <= top)
        goto done;
    if (count * (bottom - top) > X11_MAX_DRAW_PIXELS)
        goto fail;
    struct x12_pixels *pixels;
    uint32_t *dest = target_begin(target, &pixels, true);
    if (!dest)
        goto fail;
    for (int y = top; y < bottom; ++y) {
        size_t used = 0;
        for (size_t i = 0, j = count - 1; i < count; j = i++) {
            struct point a = points[j], b = points[i];
            if ((a.y > y) == (b.y > y))
                continue;
            int direction = b.y > a.y ? 1 : -1;
            double x = a.x + ((double)y - a.y) * ((double)b.x - a.x) / ((double)b.y - a.y);
            int start = x <= 0 ? 0 : x >= target.width ? target.width : (int)x + (x > (int)x);
            edges[used++] = (struct polygon_crossing){start, direction};
        }
        qsort(edges, used, sizeof(*edges), compare_crossings);
        int winding = 0;
        for (size_t i = 1; i < used; ++i) {
            winding += edges[i - 1].direction;
            if (gc->fill_rule == WindingRule ? !winding : !(i & 1))
                continue;
            for (int x = edges[i - 1].x; x < edges[i].x; ++x)
                draw_point(target, gc, dest, x, y);
        }
    }
    target_finish(client, X_FillPoly, target, pixels);
    goto done;
fail:
    request_error(client, X_FillPoly, BadAlloc, 0);
done:
    free(edges);
    free(points);
}

static void draw_segment(struct x11_raster_target target, const struct x11_gc *gc,
                         uint32_t *dest, int x, int y, int end_x, int end_y,
                         bool include_last)
{
    int dx = abs(end_x - x), dy = -abs(end_y - y), error = dx + dy;
    int sx = x < end_x ? 1 : -1, sy = y < end_y ? 1 : -1;
    while (x != end_x || y != end_y) {
        draw_point(target, gc, dest, x, y);
        int doubled = 2 * error;
        if (doubled >= dy) {
            error += dy;
            x += sx;
        }
        if (doubled <= dx) {
            error += dx;
            y += sy;
        }
    }
    if (include_last)
        draw_point(target, gc, dest, end_x, end_y);
}

static void poly_edges(struct x11_client *client, uint8_t opcode, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4), gc_id = get32(client, in + 8);
    struct x11_raster_target target = raster_target(client->server, id);
    struct x11_gc *gc = find_gc(client, gc_id);
    if (!target.depth || !gc) {
        request_error(client, opcode, target.depth ? BadGC : BadDrawable,
                      target.depth ? gc_id : id);
        return;
    }
    if (opcode != X_PolySegment && in[1] > CoordModePrevious) {
        request_error(client, opcode, BadValue, in[1]);
        return;
    }
    if (size == 12 || (opcode == X_PolyLine && size == 16))
        return;
    size_t stride = opcode == X_PolySegment ? 8 : 4;
    if (opcode != X_PolyPoint && (size - 12) / stride > X11_MAX_DRAW_PIXELS / 65536) {
        request_error(client, opcode, BadAlloc, 0);
        return;
    }
    struct x12_pixels *pixels;
    uint32_t *dest = target_begin(target, &pixels, true);
    if (!dest) {
        request_error(client, opcode, BadAlloc, 0);
        return;
    }
    int x = 0, y = 0;
    bool include_last = gc->cap_style != CapNotLast;
    for (size_t offset = 12; offset < size; offset += stride) {
        int next_x = (int16_t)get16(client, in + offset);
        int next_y = (int16_t)get16(client, in + offset + 2);
        if (opcode == X_PolySegment) {
            int end_x = (int16_t)get16(client, in + offset + 4);
            int end_y = (int16_t)get16(client, in + offset + 6);
            draw_segment(target, gc, dest, next_x, next_y, end_x, end_y, include_last);
            continue;
        }
        if (in[1] == CoordModePrevious) {
            next_x = (int16_t)(x + next_x);
            next_y = (int16_t)(y + next_y);
        }
        if (opcode == X_PolyPoint)
            draw_point(target, gc, dest, next_x, next_y);
        else if (offset > 12)
            draw_segment(target, gc, dest, x, y, next_x, next_y,
                         offset + 4 == size && include_last);
        x = next_x;
        y = next_y;
    }
    target_finish(client, opcode, target, pixels);
}

static void fill_arcs(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4), gc_id = get32(client, in + 8);
    struct x11_raster_target target = raster_target(client->server, id);
    struct x11_gc *gc = find_gc(client, gc_id);
    if (!target.depth || !gc) {
        request_error(client, X_PolyFillArc, target.depth ? BadGC : BadDrawable,
                      target.depth ? gc_id : id);
        return;
    }
    struct wlr_box bounds = {.width = target.width, .height = target.height};
    size_t remaining = X11_MAX_DRAW_PIXELS;
    for (size_t offset = 12; offset < size; offset += 12) {
        int angle = (int16_t)get16(client, in + offset + 10);
        if (angle && abs(angle) < 360 * 64) {
            request_error(client, X_PolyFillArc, BadImplementation, 0);
            return;
        }
        struct wlr_box ellipse = {.x = (int16_t)get16(client, in + offset),
            .y = (int16_t)get16(client, in + offset + 2),
            .width = get16(client, in + offset + 4), .height = get16(client, in + offset + 6)};
        struct wlr_box rect;
        if (angle && x12_box_intersection(&rect, &ellipse, &bounds)) {
            size_t area = (size_t)rect.width * rect.height;
            if (area > remaining) {
                request_error(client, X_PolyFillArc, BadAlloc, 0);
                return;
            }
            remaining -= area;
        }
    }
    if (remaining == X11_MAX_DRAW_PIXELS)
        return;
    struct x12_pixels *pixels;
    uint32_t *dest = target_begin(target, &pixels, true);
    if (!dest) {
        request_error(client, X_PolyFillArc, BadAlloc, 0);
        return;
    }
    for (size_t offset = 12; offset < size; offset += 12) {
        struct wlr_box ellipse = {.x = (int16_t)get16(client, in + offset),
            .y = (int16_t)get16(client, in + offset + 2),
            .width = get16(client, in + offset + 4), .height = get16(client, in + offset + 6)};
        struct wlr_box rect;
        if (!get16(client, in + offset + 10) || !x12_box_intersection(&rect, &ellipse, &bounds))
            continue;
        for (int y = rect.y; y < rect.y + rect.height; ++y) {
            double ey = 2.0 * (y - ellipse.y + 0.5) / ellipse.height - 1;
            for (int x = rect.x; x < rect.x + rect.width; ++x) {
                double ex = 2.0 * (x - ellipse.x + 0.5) / ellipse.width - 1;
                if (ex * ex + ey * ey <= 1.0 && gc_contains(gc, x, y)) {
                    uint32_t *pixel = dest + (size_t)y * target.width + x;
                    *pixel = draw_pixel(gc, gc->foreground, *pixel);
                }
            }
        }
    }
    target_finish(client, X_PolyFillArc, target, pixels);
}

static void write_font_metrics(struct x11_client *client, uint8_t *out,
                               const struct x11_bitmap_font *bitmap)
{
    for (size_t offset = 8; offset <= 24; offset += 16) {
        put16(client, out + offset + 2, bitmap->width);
        put16(client, out + offset + 4, bitmap->width);
        put16(client, out + offset + 6, bitmap->ascent);
        put16(client, out + offset + 8, bitmap->descent);
    }
    put16(client, out + 42, 255);
    put16(client, out + 44, '?');
    out[51] = 1;
    put16(client, out + 52, bitmap->ascent);
    put16(client, out + 54, bitmap->descent);
}

static void font_request(struct x11_client *client, uint8_t opcode, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4);
    if (opcode == X_OpenFont) {
        size_t length = get16(client, in + 8);
        if (size != 12 + padded(length)) {
            request_error(client, opcode, BadLength, 0);
            return;
        }
        if (!resource_id_available(client, id)) {
            request_error(client, opcode, BadIDChoice, id);
            return;
        }
        bool cursor_font = length == 6 && strncasecmp((const char *)in + 12, "cursor", 6) == 0;
        int index = x11_font_index((const char *)in + 12, length);
        if (!cursor_font && (index < 0 ||
                             !x11_bitmap_font_load(&client->server->fonts[index], index))) {
            if (client->server->debug)
                fprintf(stderr, "x12: X11 font unavailable: %.*s\n", (int)length, in + 12);
            request_error(client, opcode, BadName, 0);
            return;
        }
        for (size_t i = 0; i < X11_MAX_FONTS; ++i) {
            if (!client->fonts[i].id) {
                client->fonts[i] = (struct x11_font_resource){id, cursor_font, index < 0 ? 0u : (unsigned)index};
                return;
            }
        }
        request_error(client, opcode, BadAlloc, 0);
        return;
    }

    struct x11_font_resource *font = find_font_id(client, id);
    if (!font && (opcode == X_CloseFont || !find_gc(client, id))) {
        request_error(client, opcode, BadFont, id);
        return;
    }
    if (opcode == X_CloseFont) {
        font->id = 0;
        return;
    }

    unsigned index = font ? font->index : find_gc(client, id)->font_index;
    struct x11_bitmap_font *bitmap = &client->server->fonts[index];
    if (!x11_bitmap_font_load(bitmap, index)) {
        request_error(client, opcode, BadAlloc, 0);
        return;
    }
    if (opcode == X_QueryTextExtents) {
        if (in[1] > 1 || (in[1] && size == 8)) {
            request_error(client, opcode, BadLength, 0);
            return;
        }
        uint32_t width = ((size - 8) / 2 - in[1]) * bitmap->width;
        uint8_t *out = packet(client, 1);
        put16(client, out + 8, bitmap->ascent);
        put16(client, out + 10, bitmap->descent);
        put16(client, out + 12, bitmap->ascent);
        put16(client, out + 14, bitmap->descent);
        put32(client, out + 16, width);
        put32(client, out + 24, width);
        return;
    }

    uint8_t *out = packet(client, 1);
    memset(out + 32, 0, 28);
    put32(client, out + 4, 7);
    write_font_metrics(client, out, bitmap);
    client->output_size = 60;
}

static void cursor_request(struct x11_client *client, uint8_t opcode)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4);
    if (opcode == X_FreeCursor || opcode == X_RecolorCursor) {
        struct x11_cursor_resource *cursor = find_cursor(client->server, id);
        if (!cursor)
            request_error(client, opcode, BadCursor, id);
        else if (opcode == X_FreeCursor)
            cursor->id = 0;
        /* Theme cursors retain their theme colors. */
        return;
    }
    if (!resource_id_available(client, id)) {
        request_error(client, opcode, BadIDChoice, id);
        return;
    }
    uint32_t source = get32(client, in + 8), mask = get32(client, in + 12);
    const char *name;
    if (opcode == X_CreateCursor) {
        struct x11_pixmap *bitmap = find_pixmap(client->server, source);
        struct x11_pixmap *shape = find_pixmap(client->server, mask);
        if (!bitmap || (mask && !shape)) {
            request_error(client, opcode, BadPixmap, bitmap ? mask : source);
            return;
        }
        if (bitmap->depth != 1 || (shape && (shape->depth != 1 ||
            shape->width != bitmap->width || shape->height != bitmap->height))) {
            request_error(client, opcode, BadMatch, 0);
            return;
        }
        if (get16(client, in + 28) > bitmap->width ||
            get16(client, in + 30) > bitmap->height) {
            request_error(client, opcode, BadMatch, 0);
            return;
        }
        /* Games use an empty mask to hide the pointer during camera control. */
        name = "default";
        if (shape) {
            size_t count = (size_t)shape->width * shape->height;
            size_t i = 0;
            while (i < count && !(shape->pixels->data[i] & 1))
                ++i;
            if (i == count)
                name = "none";
        }
    } else {
        struct x11_font_resource *font = find_font_id(client, source);
        struct x11_font_resource *mask_font = find_font_id(client, mask);
        if (!font || (mask && !mask_font)) {
            request_error(client, opcode, BadFont, font ? mask : source);
            return;
        }
        unsigned glyph = get16(client, in + 16);
        name = font->cursor_font ? x11_cursor_glyph_name(glyph) :
                           glyph <= 255 ? "text" : NULL;
        if (!name) {
            request_error(client, opcode, BadValue, get16(client, in + 16));
            return;
        }
    }
    size_t index = 0;
    while (index < client->cursor_capacity && client->cursors[index].id)
        ++index;
    if (index == client->cursor_capacity) {
        size_t capacity = index ? index * 2 : 32;
        struct x11_cursor_resource *cursors = capacity <= X11_MAX_CURSORS ?
            realloc(client->cursors, capacity * sizeof(*cursors)) : NULL;
        if (!cursors) {
            request_error(client, opcode, BadAlloc, 0);
            return;
        }
        memset(cursors + index, 0, (capacity - index) * sizeof(*cursors));
        client->cursors = cursors;
        client->cursor_capacity = capacity;
    }
    client->cursors[index] = (struct x11_cursor_resource){id, name};
}

static void poly_text(struct x11_client *client, uint8_t opcode, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4), gc_id = get32(client, in + 8);
    struct x11_raster_target target = raster_target(client->server, id);
    struct x11_gc *gc = find_gc(client, gc_id);
    if (!target.depth || !gc) {
        request_error(client, opcode, target.depth ? BadGC : BadDrawable,
                      target.depth ? gc_id : id);
        return;
    }

    unsigned unit = opcode == X_PolyText8 ? 1 : 2;
    struct x11_bitmap_font *font = &client->server->fonts[gc->font_index];
    if (!x11_bitmap_font_load(font, gc->font_index)) {
        request_error(client, opcode, BadAlloc, 0);
        return;
    }
    struct x12_pixels *pixels;
    uint32_t *dest = target_begin(target, &pixels, true);
    if (!dest) {
        request_error(client, opcode, BadAlloc, 0);
        return;
    }
    int x = (int16_t)get16(client, in + 12);
    int baseline = (int16_t)get16(client, in + 14);
    size_t offset = 16;
    while (size - offset >= 2) {
        unsigned count = in[offset++];
        if (count == 255) {
            if (size - offset < 4) {
                request_error(client, opcode, BadLength, 0);
                break;
            }
            /* Font-shift IDs are big endian in both request byte orders. */
            uint32_t font_id = 0;
            for (unsigned i = 0; i < 4; ++i)
                font_id = (font_id << 8) | in[offset++];
            struct x11_font_resource *shift = find_font_id(client, font_id);
            if (!shift || shift->cursor_font) {
                request_error(client, opcode, BadFont, font_id);
                break;
            }
            gc->font_index = shift->index;
            font = &client->server->fonts[shift->index];
            continue;
        }
        x += (int8_t)in[offset++];
        if (count * unit > size - offset) {
            request_error(client, opcode, BadLength, 0);
            break;
        }
        for (unsigned i = 0; i < count; ++i, offset += unit, x += (int)font->width) {
            unsigned ch = unit == 1 ? in[offset] : in[offset] ? '?' : in[offset + 1];
            if (x <= -(int)font->width || x >= target.width)
                continue;
            for (int row = 0; row < (int)(font->ascent + font->descent); ++row) {
                int y = baseline - (int)font->ascent + row;
                if (y < 0 || y >= target.height)
                    continue;
                for (int col = 0; col < (int)font->width; ++col) {
                    if (x + col < 0 || x + col >= target.width ||
                        !(font->rows[ch][row] & (1u << col)) || !gc_contains(gc, x + col, y))
                        continue;
                    uint32_t *pixel = &dest[(size_t)y * target.width + x + col];
                    *pixel = draw_pixel(gc, gc->foreground, *pixel);
                }
            }
        }
    }
    target_finish(client, opcode, target, pixels);
}

static void image_text(struct x11_client *client, uint8_t opcode, size_t size)
{
    const uint8_t *in = client->input;
    unsigned unit = opcode == X_ImageText8 ? 1 : 2;
    unsigned count = in[1];
    if (size != 16 + padded(count * unit)) {
        request_error(client, opcode, BadLength, 0);
        return;
    }
    uint32_t drawable = get32(client, in + 4), gc_id = get32(client, in + 8);
    struct x11_raster_target target = raster_target(client->server, drawable);
    struct x11_gc *gc = find_gc(client, gc_id);
    if (!target.depth || !gc) {
        request_error(client, opcode, target.depth ? BadGC : BadDrawable, target.depth ? gc_id : drawable);
        return;
    }
    int x = (int16_t)get16(client, in + 12);
    struct x11_bitmap_font *font = &client->server->fonts[gc->font_index];
    if (!x11_bitmap_font_load(font, gc->font_index)) {
        request_error(client, opcode, BadAlloc, 0);
        return;
    }
    int top = (int16_t)get16(client, in + 14) - (int)font->ascent;
    const struct wlr_box bounds = {.width = target.width, .height = target.height};
    const struct wlr_box text = {x, top, count * (int)font->width,
        (int)(font->ascent + font->descent)};
    struct wlr_box rect;
    if (!x12_box_intersection(&rect, &bounds, &text))
        return;

    struct x12_pixels *pixels;
    uint32_t *data = target_begin(target, &pixels, true);
    if (!data) {
        request_error(client, opcode, BadAlloc, 0);
        return;
    }
    /* ImageText uses GXcopy for both the foreground and the background. */
    struct x11_gc copy = *gc;
    copy.function = GXcopy;
    for (int row = rect.y; row < rect.y + rect.height; ++row) {
        uint32_t *dst = data + (size_t)row * target.width;
        for (int col = rect.x; col < rect.x + rect.width; ++col) {
            unsigned off = col - x, index = off / (int)font->width;
            unsigned ch = in[16 + index * unit];
            if (unit == 2)
                ch = ch ? '?' : in[17 + index * unit];
            bool marked = font->rows[ch][row - top] & (1u << (off % (int)font->width));
            if (!gc_contains(gc, col, row)) continue;
            dst[col] = draw_pixel(&copy, marked ? gc->foreground : gc->background, dst[col]) &
                drawable_mask(target.depth);
        }
    }
    target_finish(client, opcode, target, pixels);
}

static void intern_atom(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    size_t length = get16(client, in + 4);
    uint32_t id;
    if (size != 8 + padded(length))
        request_error(client, X_InternAtom, BadLength, 0);
    else if (in[1] > 1)
        request_error(client, X_InternAtom, BadValue, in[1]);
    else if (!x11_atom_intern(&client->server->atoms, (const char *)in + 8,
                              length, in[1], &id))
        request_error(client, X_InternAtom, BadAlloc, 0);
    else
        put32(client, packet(client, 1) + 8, id);
}

static void atom_name(struct x11_client *client, uint32_t id)
{
    size_t length;
    const char *name = x11_atom_name(&client->server->atoms, id, &length);
    if (!name) {
        request_error(client, X_GetAtomName, BadAtom, id);
        return;
    }
    uint8_t *out = packet(client, 1);
    put32(client, out + 4, padded(length) / 4);
    put16(client, out + 8, length);
    memset(out + 32, 0, padded(length));
    memcpy(out + 32, name, length);
    client->output_size += padded(length);
}

static void send_property_event(struct x11_client *client, uint32_t id,
                                uint32_t atom, uint8_t state)
{
    uint8_t *out = queue_event(client, PropertyNotify);
    if (!out)
        return;
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    put32(client, out + 4, id);
    put32(client, out + 8, atom);
    put32(client, out + 12, (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
    out[16] = state;
}

static void property_notify(struct x12_x11 *server, struct x11_window *window,
                            uint32_t atom, uint8_t state)
{
    export_damage(window);
    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link) {
        uint32_t mask = window ? window->events[client->slot] : client->root_events;
        if (mask & PropertyChangeMask)
            send_property_event(client, window ? window->id : X11_ROOT, atom, state);
    }
}

static uint32_t server_atom(struct x12_x11 *s, const char *name)
{
    uint32_t id = 0;
    x11_atom_intern(&s->atoms, name, strlen(name), false, &id);
    return id;
}

#include "selection.inc"
#include "xdnd.inc"

static void property_request(struct x11_client *client, uint8_t opcode, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4);
    struct x11_window *window = find_window(client->server, id);
    if (id != X11_ROOT && !window) {
        request_error(client, opcode, BadWindow, id);
        return;
    }
    struct wl_list *properties = window ? &window->properties : &client->server->root_properties;
    if (opcode == X_ListProperties) {
        uint8_t *out = packet(client, 1);
        unsigned count = wl_list_length(properties);
        put32(client, out + 4, count);
        put16(client, out + 8, count);
        struct x11_property *property;
        wl_list_for_each(property, properties, link) {
            put32(client, out + client->output_size, property->atom);
            client->output_size += 4;
        }
        return;
    }

    uint32_t atom = get32(client, in + 8);
    if (!x11_atom_exists(&client->server->atoms, atom)) {
        request_error(client, opcode, BadAtom, atom);
        return;
    }
    if (opcode == X_DeleteProperty) {
        struct x11_property *property = x11_property_find(properties, atom);
        if (property) {
            x11_property_remove(property);
            property_notify(client->server, window, atom, PropertyDelete);
            clip_property(client->server, window, atom, PropertyDelete, client);
        }
        return;
    }

    uint32_t type = get32(client, in + 12);
    if ((type || opcode == X_ChangeProperty) && !x11_atom_exists(&client->server->atoms, type)) {
        request_error(client, opcode, BadAtom, type);
        return;
    }
    if (opcode == X_ChangeProperty) {
        uint8_t format = in[16], mode = in[1];
        if ((format != 8 && format != 16 && format != 32) || mode > PropModeAppend) {
            request_error(client, opcode, BadValue, mode > PropModeAppend ? mode : format);
            return;
        }
        uint64_t bytes = (uint64_t)get32(client, in + 20) * (format / 8);
        if (bytes > size - 24 || padded((size_t)bytes) != size - 24) {
            request_error(client, opcode, BadLength, 0);
            return;
        }
        if (bytes > X11_MAX_PROPERTY_BYTES) {
            if (client->server->debug) {
                size_t name_length;
                const char *name = x11_atom_name(&client->server->atoms, atom, &name_length);
                fprintf(stderr, "x12: property %.*s exceeds size limit (%llu bytes)\n",
                        (int)name_length, name, (unsigned long long)bytes);
            }
            request_error(client, opcode, BadAlloc, 0);
            return;
        }
        uint8_t *swapped = NULL;
        const uint8_t *value = in + 24;
        if (bytes && client->big_endian && format != 8) {
            swapped = malloc((size_t)bytes);
            if (!swapped) {
                request_error(client, opcode, BadAlloc, 0);
                return;
            }
            x11_property_copy(swapped, value, bytes, format, true);
            value = swapped;
        }
        int error = x11_property_change(&client->server->property_bytes, properties,
                                        atom, type, format, mode, value, bytes);
        free(swapped);
        if (error != Success) {
            if (error == BadAlloc && client->server->debug) {
                size_t name_length;
                const char *name = x11_atom_name(&client->server->atoms, atom, &name_length);
                size_t stored = 0;
                struct x11_property *entry;
                wl_list_for_each(entry, properties, link)
                    stored += entry->size;
                fprintf(stderr, "x12: ChangeProperty window=%#x atom=%.*s request=%llu bytes "
                        "existing=%d properties/%zu bytes mode=%u\n",
                        id, (int)name_length, name, (unsigned long long)bytes,
                        wl_list_length(properties), stored, mode);
            }
            request_error(client, opcode, error, 0);
        } else {
            property_notify(client->server, window, atom, PropertyNewValue);
            clip_property(client->server, window, atom, PropertyNewValue, client);
            if (window && client == window->owner && format == 32 && (atom == 40 || atom == type))
                position_client_frame(window);
        }
        return;
    }

    if (in[1] > 1) {
        request_error(client, opcode, BadValue, in[1]);
        return;
    }
    struct x11_property *property = x11_property_find(properties, atom);
    if (!property) {
        packet(client, 1);
        return;
    }
    bool matches = !type || type == property->type;
    uint64_t offset = matches ? 4 * (uint64_t)get32(client, in + 16) : 0;
    if (offset > property->size) {
        request_error(client, opcode, BadValue, get32(client, in + 16));
        return;
    }
    uint64_t limit = matches ? 4 * (uint64_t)get32(client, in + 20) : 0;
    size_t length = property->size - offset;
    if (length > limit)
        length = limit;
    size_t remaining = property->size - offset - length;
    if (!reserve_reply(client, padded(length))) {
        request_error(client, opcode, BadAlloc, 0);
        return;
    }
    uint8_t *out = packet(client, 1);
    out[1] = property->format;
    put32(client, out + 4, padded(length) / 4);
    put32(client, out + 8, property->type);
    put32(client, out + 12, remaining);
    put32(client, out + 16, length / (property->format / 8));
    memset(out + 32, 0, padded(length));
    x11_property_copy(out + 32, property->value + offset, length,
                      property->format, client->big_endian);
    client->output_size += padded(length);
    if (in[1] && matches && !remaining) {
        x11_property_remove(property);
        property_notify(client->server, window, atom, PropertyDelete);
        clip_property(client->server, window, atom, PropertyDelete, client);
    }
}

static void put_rgb(struct x11_client *client, uint8_t *out, struct x11_rgb color)
{
    put16(client, out, color.red);
    put16(client, out + 2, color.green);
    put16(client, out + 4, color.blue);
}

static void color_request(struct x11_client *client, uint8_t opcode, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t colormap = get32(client, in + 4);
    if (!valid_colormap(client->server, colormap)) {
        request_error(client, opcode, BadColor, colormap);
        return;
    }
    if (opcode == X_FreeColors)
        return;  /* The default TrueColor visual has immutable color cells. */
    if (opcode == X_QueryColors) {
        size_t count = (size - 8) / 4;
        if (count > UINT16_MAX || count > (client->output_capacity - 32) / 8) {
            request_error(client, opcode, BadAlloc, 0);
            return;
        }
        uint8_t *out = packet(client, 1);
        put32(client, out + 4, count * 2);
        put16(client, out + 8, count);
        memset(out + 32, 0, count * 8);
        for (size_t i = 0; i < count; ++i)
            put_rgb(client, out + 32 + i * 8, x11_rgb_from_pixel(get32(client, in + 8 + i * 4)));
        client->output_size += count * 8;
        return;
    }

    if (opcode == X_AllocColor) {
        struct x11_rgb rgb = {get16(client, in + 8), get16(client, in + 10),
                              get16(client, in + 12)};
        uint32_t pixel = x11_rgb_to_pixel(rgb);
        uint8_t *out = packet(client, 1);
        put_rgb(client, out + 8, x11_rgb_from_pixel(pixel));
        put32(client, out + 16, pixel);
        return;
    }

    size_t length = get16(client, in + 8);
    if (size != 12 + padded(length)) {
        request_error(client, opcode, BadLength, 0);
        return;
    }
    struct x11_rgb exact;
    if (!x11_rgb_lookup((const char *)in + 12, length, &exact)) {
        request_error(client, opcode, BadName, 0);
        return;
    }
    uint32_t pixel = x11_rgb_to_pixel(exact);
    uint8_t *out = packet(client, 1);
    size_t start = 8;
    if (opcode == X_AllocNamedColor) {
        put32(client, out + 8, pixel);
        start = 12;
    }
    put_rgb(client, out + start, exact);
    put_rgb(client, out + start + 6, x11_rgb_from_pixel(pixel));
}

static void keyboard_request(struct x11_client *client, uint8_t opcode)
{
    struct wlr_keyboard *keyboard =
        client->server->compositor->seat->keyboard_state.keyboard;
    struct xkb_keymap *keymap = keyboard && keyboard->keymap ?
        keyboard->keymap : client->server->default_keymap;

    if (opcode == X_GetModifierMapping) {
        struct x11_modifier_map map;
        if (x11_modifier_map(keymap, &map) < 0) {
            request_error(client, opcode, BadAlloc, 0);
            return;
        }
        uint8_t *out = packet(client, 1);
        out[1] = map.width;
        put32(client, out + 4, map.width * 2);
        for (unsigned i = 0; i < X11_MODIFIER_COUNT; ++i) {
            uint8_t *group = out + client->output_size;
            memcpy(group, map.keys[i], map.width);
            client->output_size += map.width;
        }
        return;
    }

    unsigned first = client->input[4], count = client->input[5];
    if (first < X11_MIN_KEYCODE || first + count > X11_MAX_KEYCODE + 1) {
        request_error(client, opcode, BadValue, first < X11_MIN_KEYCODE ? first : count);
        return;
    }
    uint8_t *out = packet(client, 1);
    out[1] = X11_KEYSYMS_PER_KEY;
    put32(client, out + 4, count * X11_KEYSYMS_PER_KEY);
    for (unsigned i = 0; i < count; ++i) {
        uint32_t symbols[X11_KEYSYMS_PER_KEY];
        x11_keysyms(keymap, first + i, symbols);
        for (unsigned j = 0; j < X11_KEYSYMS_PER_KEY; ++j) {
            put32(client, out + client->output_size, symbols[j]);
            client->output_size += 4;
        }
    }
}

static int update_key_grab(struct x11_client *client, uint32_t window, uint8_t keycode,
                           uint16_t modifiers, bool ungrab, uint32_t xi_events)
{
    struct x11_key_grab *available = NULL;
    for (size_t i = 0; i < X11_MAX_KEY_GRABS; ++i) {
        struct x11_key_grab *grab = &client->server->key_grabs[i];
        if (!grab->client) {
            if (!available)
                available = grab;
            continue;
        }
        if (grab->window != window ||
            (keycode && grab->keycode && keycode != grab->keycode) ||
            (modifiers != AnyModifier && grab->modifiers != AnyModifier &&
             modifiers != grab->modifiers))
            continue;
        if (ungrab) {
            if (grab->client == client && (!keycode || keycode == grab->keycode) &&
                (modifiers == AnyModifier || modifiers == grab->modifiers))
                *grab = (struct x11_key_grab){0};
        } else if (grab->client == client && grab->keycode == keycode &&
                   grab->modifiers == modifiers) {
            grab->xi_events = xi_events;
            return Success;
        } else if (grab->client != client) {
            return BadAccess;
        }
    }
    if (ungrab)
        return Success;
    if (!available) {
        return BadAlloc;
    }
    *available = (struct x11_key_grab){
        .client = client,
        .window = window,
        .modifiers = modifiers,
        .keycode = keycode, .xi_events = xi_events,
    };
    return Success;
}

static void key_grab_request(struct x11_client *client, uint8_t opcode)
{
    const uint8_t *in = client->input;
    uint32_t window = get32(client, in + 4);
    uint16_t modifiers = get16(client, in + 8);
    uint8_t keycode = opcode == X_GrabKey ? in[10] : in[1];
    struct x11_window *target = find_window(client->server, window);
    if (!target && window != X11_ROOT) {
        request_error(client, opcode, BadWindow, window);
        return;
    }
    if ((modifiers != AnyModifier && modifiers > 0xff) ||
        (keycode != 0 && keycode < X11_MIN_KEYCODE)) {
        request_error(client, opcode, BadValue,
                      modifiers != AnyModifier && modifiers > 0xff ? modifiers : keycode);
        return;
    }
    if (opcode == X_GrabKey &&
        (in[1] > 1 || in[11] > GrabModeAsync || in[12] > GrabModeAsync)) {
        request_error(client, opcode, BadValue, 0);
        return;
    }

    /* Wildcard ungrabs are used to reset bindings. Wildcard grabs need
     * full keyboard grab semantics before they can be offered to clients. */
    if (opcode == X_GrabKey && keycode == AnyKey) {
        request_error(client, opcode, BadImplementation, keycode);
        return;
    }

    int error = update_key_grab(client, window, keycode, modifiers, opcode == X_UngrabKey, 0);
    if (error) request_error(client, opcode, error, error == BadAccess ? window : 0);
}

static struct x11_window *export_capture(struct x12_x11 *server)
{
    struct x11_window *grab = server->export_pointer_grab;
    if (!grab || !grab->exported || !grab->view.explicit_pointer_grab ||
        !window_descends_from(find_window(server, server->export_hover), grab) ||
        !window_descends_from(find_window(server, server->export_focus), grab))
        return NULL;
    const char *name = grab->view.grab_cursor_name ?
        grab->view.grab_cursor_name : grab->view.cursor_name;
    return name && !strcmp(name, "none") ? grab : NULL;
}

bool x12_x11_export_captured(struct x12_x11 *server)
{
    return export_capture(server) != NULL;
}

static void move_export_capture(struct x11_window *grab, uint32_t time, double x, double y)
{
    int ox = 0, oy = 0;
    window_origin(grab, &ox, &oy);
    x12_export_move(grab->owner->server->export, grab->id, time, x - ox, y - oy);
}

bool x12_x11_export_motion(struct x12_x11 *server, uint32_t time, double dx, double dy,
                           double raw_x, double raw_y)
{
    if (!server || !server->export_hover || !server->export_focus) return false;
    struct x11_window *grab = export_capture(server);
    if (!grab) {
        x12_x11_relative_motion(server, time, dx, dy, raw_x, raw_y);
        return false;
    }
    raw_x *= server->compositor->capture_scale;
    raw_y *= server->compositor->capture_scale;
    x12_x11_relative_motion(server, time, raw_x, raw_y, raw_x, raw_y);
    move_export_capture(grab, time, server->export_pointer_x + raw_x,
                        server->export_pointer_y + raw_y);
    return true;
}

static void warp_pointer(struct x11_client *client)
{
    const uint8_t *in = client->input;
    uint32_t src_id = get32(client, in + 4), dst_id = get32(client, in + 8);
    struct x11_window *src = find_window(client->server, src_id);
    struct x11_window *dst = find_window(client->server, dst_id);
    bool xi = in[0] == X11_XINPUT;
    bool valid_src = src || src_id == None || src_id == X11_ROOT;
    bool valid_dst = dst || dst_id == None || dst_id == X11_ROOT;
    if (!valid_src || !valid_dst) {
        request_error(client, X_WarpPointer, BadWindow, !valid_src ? src_id : dst_id);
        return;
    }

    struct x12_server *server = client->server->compositor;
    if (server->constraint)
        return;
    struct x11_window *grab = export_capture(client->server);
    double current_x = grab ? client->server->export_pointer_x : server->cursor.x;
    double current_y = grab ? client->server->export_pointer_y : server->cursor.y;
    if (src_id != None) {
        if (src && !window_viewable(src))
            return;
        int sx = 0, sy = 0;
        if (src)
            window_origin(src, &sx, &sy);
        int width = src ? src->width : client->server->width;
        int height = src ? src->height : client->server->height;
        double left = xi ? (int32_t)get32(client, in + 12) / 65536.0 : (int16_t)get16(client, in + 12);
        double top = xi ? (int32_t)get32(client, in + 16) / 65536.0 : (int16_t)get16(client, in + 14);
        int w = get16(client, in + (xi ? 20 : 16)), h = get16(client, in + (xi ? 22 : 18));
        double x = current_x - sx, y = current_y - sy;
        if (x < 0 || y < 0 || x >= width || y >= height ||
            x < left || y < top || (w && x >= left + w) || (h && y >= top + h))
            return;
    }

    int dx = 0, dy = 0;
    if (dst)
        window_origin(dst, &dx, &dy);
    double x = (dst_id == None ? current_x : dx) +
        (xi ? (int32_t)get32(client, in + 24) / 65536.0 : (int16_t)get16(client, in + 20));
    double y = (dst_id == None ? current_y : dy) +
        (xi ? (int32_t)get32(client, in + 28) / 65536.0 : (int16_t)get16(client, in + 22));
    if (current_x == x && current_y == y)
        return;
    if (grab) {
        move_export_capture(grab, monotonic_ms(), x, y);
        return;
    }
    x12_cursor_warp(server, x, y);

    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t time = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    x12_pointer_motion(server, time);
    x12_seat_frame(server);
}

static void translate_coordinates(struct x11_client *client)
{
    const uint8_t *in = client->input;
    uint32_t src_id = get32(client, in + 4), dst_id = get32(client, in + 8);
    struct x11_window *src = find_window(client->server, src_id);
    struct x11_window *dst = find_window(client->server, dst_id);
    if ((!src && src_id != X11_ROOT) || (!dst && dst_id != X11_ROOT)) {
        request_error(client, X_TranslateCoords, BadWindow,
                      !src && src_id != X11_ROOT ? src_id : dst_id);
        return;
    }

    int src_x = 0, src_y = 0, dst_x = 0, dst_y = 0;
    if (src)
        window_origin(src, &src_x, &src_y);
    if (dst)
        window_origin(dst, &dst_x, &dst_y);
    int x = src_x + (int16_t)get16(client, in + 12) - dst_x;
    int y = src_y + (int16_t)get16(client, in + 14) - dst_y;

    uint32_t child_id = None;
    struct x11_window *child;
    wl_list_for_each_reverse(child, children_of(client->server, dst), sibling) {
        if (!child->mapped) continue;
        if (x >= child->x && x < child->x + child->width + 2 * child->border_width &&
            y >= child->y && y < child->y + child->height + 2 * child->border_width) {
            child_id = child->id;
            break;
        }
    }
    uint8_t *out = packet(client, 1);
    out[1] = 1;
    put32(client, out + 8, child_id);
    put16(client, out + 12, (uint16_t)x);
    put16(client, out + 14, (uint16_t)y);
}

static void query_pointer(struct x11_client *client, uint32_t id)
{
    struct x11_window *window = find_window(client->server, id);
    if (!window && id != X11_ROOT) {
        request_error(client, X_QueryPointer, BadWindow, id);
        return;
    }
    struct x12_server *compositor = client->server->compositor;
    double x = compositor->cursor.x, y = compositor->cursor.y;
    struct x11_window *hover = find_window(client->server, client->server->export_hover);
    struct x11_window *toplevel = window;
    while (toplevel && toplevel->parent)
        toplevel = toplevel->parent;
    struct x11_window *hover_toplevel = hover;
    while (hover_toplevel && hover_toplevel->parent)
        hover_toplevel = hover_toplevel->parent;
    bool over_export = hover && (!toplevel || hover_toplevel == toplevel);
    if (over_export) {
        x = client->server->export_pointer_x;
        y = client->server->export_pointer_y;
    } else if (toplevel && toplevel->exported) {
        if (toplevel->export_pointer_offset_valid) {
            x += toplevel->export_pointer_offset_x;
            y += toplevel->export_pointer_offset_y;
        }
    }
    struct x11_window *hit = over_export ? hover : NULL;
    if (!over_export && (!toplevel || !toplevel->exported))
        hit = window_at_point(compositor, x, y);
    uint32_t child = child_under(window, hit);

    int origin_x = 0, origin_y = 0;
    if (window)
        window_origin(window, &origin_x, &origin_y);
    uint16_t state = 0;
    struct wlr_keyboard *keyboard = compositor->seat->keyboard_state.keyboard;
    if (keyboard)
        state = x12_modifier_mask(keyboard, x12_event_modifiers(&compositor->modifiers));
    for (unsigned code = BTN_LEFT; code <= BTN_MIDDLE; ++code) {
        if (compositor->pointer_grab_buttons & (1u << (code - BTN_LEFT)))
            state |= Button1Mask << (x11_button(code) - 1);
    }
    uint8_t *out = packet(client, 1);
    out[1] = 1;
    put32(client, out + 8, X11_ROOT);
    put32(client, out + 12, child);
    if (client->input[0] == X11_XINPUT) {
        out[1] = X_XIQueryPointer;
        memset(out + 32, 0, 28);
        client->output_size = 60;
        put32(client, out + 4, 7);
        put32(client, out + 16, xi_coord(x));
        put32(client, out + 20, xi_coord(y));
        put32(client, out + 24, xi_coord(x - origin_x));
        put32(client, out + 28, xi_coord(y - origin_y));
        out[32] = 1;
        put16(client, out + 34, 1);
        put32(client, out + 36, state & 255);
        put32(client, out + 48, state & 255);
        out[56] = (state >> 7) & 0x3e;
        return;
    }
    put16(client, out + 16, (uint16_t)event_coordinate(x));
    put16(client, out + 18, (uint16_t)event_coordinate(y));
    put16(client, out + 20, (uint16_t)event_coordinate(x - origin_x));
    put16(client, out + 22, (uint16_t)event_coordinate(y - origin_y));
    put16(client, out + 24, state);
}

static void set_input_focus(struct x11_client *client)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4);
    struct x12_server *compositor = client->server->compositor;
    if (in[1] > RevertToParent) {
        request_error(client, X_SetInputFocus, BadValue, in[1]);
        return;
    }
    if (id == None) {
        client->server->focus_return = NULL;
        if (client->server->export_focus)
            x12_x11_export_focus(client->server, 0);
        if (compositor->focused && compositor->focused->input == window_input)
            x12_window_set_focus(compositor, NULL);
        return;
    }
    struct x11_window *window = find_window(client->server, id);
    if (!window) {
        request_error(client, X_SetInputFocus,
                      id == PointerRoot || id == X11_ROOT ? BadImplementation : BadWindow, id);
        return;
    }
    if (!window_viewable(window)) {
        request_error(client, X_SetInputFocus, BadMatch, id);
        return;
    }
    struct x11_window *root = window;
    while (root->parent) root = root->parent;
    /* MapWindow and SetInputFocus can arrive in the same dispatch, before
     * the first export. Only the nested seat can focus a new toplevel. */
    if (root->exported || (!root->wayland && x12_export_ready(client->server->export))) {
        struct x11_window *focused = find_window(client->server, client->server->export_focus);
        if (window_descends_from(focused, root))
            x12_x11_export_focus(client->server, window->id);
        return;
    }
    struct x11_client *wm = redirect_manager(client->server, NULL);
    if (!window->override_redirect || !wm || client == wm || in[1] == RevertToNone) {
        client->server->focus_return = NULL;
    } else if (compositor->focused) {
        struct x12_window *current = compositor->focused;
        struct x11_window *previous = current->x11_proxy;
        if (!previous && current->input == window_input)
            previous = wl_container_of(current, previous, view);
        /* Repeated SetInputFocus and nested popups must not replace the
         * managed target with another transient window. */
        if (previous && !previous->override_redirect && previous->owner != wm &&
            previous->view.focusable && window_viewable(previous))
            client->server->focus_return = previous;
    }
    x12_window_set_focus(compositor, window->wayland ? window->wayland : &window->view);
}

static int update_button_grab(struct x11_window *window, struct x11_button_grab request,
                              bool ungrab)
{
    struct x11_client *client = request.client;
    uint8_t button = request.button;
    uint16_t modifiers = request.modifiers;
    struct x11_button_grab *available = NULL;
    for (size_t i = 0; i < 32; ++i) {
        struct x11_button_grab *grab = &window->grabs[i];
        if (!grab->client) {
            if (!available)
                available = grab;
            continue;
        }
        if (ungrab) {
            if (grab->client == client && (!button || grab->button == button) &&
                (modifiers == AnyModifier || grab->modifiers == modifiers))
                grab->client = NULL;
        } else if ((!grab->button || !button || grab->button == button) &&
                   (grab->modifiers == AnyModifier || modifiers == AnyModifier ||
                    grab->modifiers == modifiers)) {
            if (grab->client != client) {
                return BadAccess;
            }
            if (grab->button == button && grab->modifiers == modifiers)
                available = grab;
        }
    }
    if (ungrab)
        return Success;
    if (!available) {
        return BadAlloc;
    }
    *available = request;
    return Success;
}

static void button_grab_request(struct x11_client *client, uint8_t opcode)
{
    const uint8_t *in = client->input;
    bool ungrab = opcode == X_UngrabButton;
    uint32_t id = get32(client, in + 4);
    struct x11_window *window = find_window(client->server, id);
    uint8_t button = ungrab ? in[1] : in[20];
    uint16_t modifiers = get16(client, in + (ungrab ? 8 : 22));
    if (!window) {
        request_error(client, opcode, id == X11_ROOT ? BadImplementation : BadWindow, id);
        return;
    }
    if (modifiers > 255 && modifiers != AnyModifier) {
        request_error(client, opcode, BadValue, modifiers);
        return;
    }
    if (!ungrab && (in[1] > 1 || in[10] > GrabModeAsync || in[11] != GrabModeAsync ||
                    get32(client, in + 16))) {
        request_error(client, opcode, BadImplementation, 0);
        return;
    }

    uint32_t confine = ungrab ? None : get32(client, in + 12);
    if (confine && confine != X11_ROOT && !find_window(client->server, confine)) {
        request_error(client, opcode, BadWindow, confine);
        return;
    }
    int error = update_button_grab(window, (struct x11_button_grab){
        .client = client, .modifiers = modifiers, .mask = ungrab ? 0 : get16(client, in + 8),
        .button = button, .owner_events = in[1],
        .synchronous = !ungrab && in[10] == GrabModeSync, .confine = confine,
    }, ungrab);
    if (error) request_error(client, opcode, error, error == BadAccess ? id : 0);
}

/* Apply EWMH fullscreen changes only when X12 manages the nested
 * desktop. Other state atoms remain owned by the client. */
static void export_state_request(struct x11_client *sender, const uint8_t *event)
{
    struct x12_x11 *server = sender->server;
    struct x11_window *window = find_window(server, get32(sender, event + 4));
    uint32_t action = get32(sender, event + 12);
    uint32_t fullscreen = server_atom(server, "_NET_WM_STATE_FULLSCREEN");
    if (!window || window->parent || action > 2 ||
        (get32(sender, event + 16) != fullscreen && get32(sender, event + 20) != fullscreen))
        return;
    uint32_t atom = server_atom(server, "_NET_WM_STATE");
    struct x11_property *state = x11_property_find(&window->properties, atom);
    if (state && (state->format != 32 || state->type != XA_ATOM)) return;
    size_t count = state ? state->size / 4 : 0;
    uint32_t *values = malloc((count + 1) * sizeof(*values));
    if (!values) return;
    size_t kept = 0;
    for (size_t i = 0; i < count; ++i) {
        memcpy(&values[kept], state->value + i * 4, 4);
        if (values[kept] != fullscreen) ++kept;
    }
    bool present = kept != count;
    bool enable = action == 2 ? !present : action == 1;
    if (enable) values[kept++] = fullscreen;
    if (enable != present && x11_property_change(&server->property_bytes, &window->properties,
            atom, XA_ATOM, 32, PropModeReplace, (const uint8_t *)values, kept * 4) == Success)
        property_notify(server, window, atom, PropertyNewValue);
    free(values);
}

static void send_event_request(struct x11_client *sender)
{
    const uint8_t *in = sender->input;
    struct x12_x11 *server = sender->server;
    uint32_t id = get32(sender, in + 4), mask = get32(sender, in + 8);
    /* Clients can forward events already marked synthetic. */
    uint8_t type = in[12] & 0x7f;
    if (in[1] > 1 || type < KeyPress || (type > MappingNotify && type != X11_SHM_EVENT)) {
        request_error(sender, X_SendEvent, BadValue, in[1] > 1 ? in[1] : type);
        return;
    }
    if (id == X11_ROOT && type == ClientMessage && in[13] == 32 &&
        x12_export_ready(server->export) && get32(sender, in + 20) == server_atom(server, "_NET_WM_STATE"))
        export_state_request(sender, in + 12);
    if (id == X11_ROOT && type == SelectionNotify && get32(sender, in + 20) == X11_ROOT) {
        clip_reply(sender, in + 12);
        return;
    }
    if (id == InputFocus) {
        struct x12_window *focused = server->compositor->focused;
        if (!focused || focused->input != window_input)
            return;
        struct x11_window *window = wl_container_of(focused, window, view);
        id = window->id;
    } else if (id == PointerWindow) {
        struct x12_cursor *cursor = &server->compositor->cursor;
        struct x11_window *hit = window_at_point(server->compositor, cursor->x, cursor->y);
        id = hit ? hit->id : X11_ROOT;
    }
    struct x11_window *window = find_window(server, id);
    if (!window && id != X11_ROOT) {
        request_error(sender, X_SendEvent, BadWindow, id);
        return;
    }
    const uint8_t *event = in + 12;
    if (window && window->wayland && !mask && type == ClientMessage && event[1] == 32) {
        if (xdnd_message(sender, window, event)) return;
        uint32_t protocols = 0, delete_window = 0;
        x11_atom_intern(&server->atoms, "WM_PROTOCOLS", 12, true, &protocols);
        x11_atom_intern(&server->atoms, "WM_DELETE_WINDOW", 16, true, &delete_window);
        if (protocols && delete_window && get32(sender, event + 8) == protocols &&
            get32(sender, event + 12) == delete_window && window->wayland->close)
            window->wayland->close(window->wayland);
        return;
    }

    while (true) {
        bool delivered = false;
        struct x11_client *client;
        wl_list_for_each(client, &server->clients, link) {
            uint32_t selected = window ? window->events[client->slot] : client->root_events;
            if (mask ? !(selected & mask) : !window || window->owner != client)
                continue;
            if (client->big_endian != sender->big_endian &&
                (type < KeyPress || (type > MotionNotify && type != ClientMessage &&
                                     type != ConfigureNotify && type != SelectionNotify &&
                                     type != X11_SHM_EVENT)))
                continue;
            uint8_t *out = queue_event(client, type | 128);
            if (!out)
                continue;
            delivered = true;
            out[1] = event[1];
            memcpy(out + 4, event + 4, 28);
            if (client->big_endian == sender->big_endian)
                continue;
            if (type <= MotionNotify) {
                for (size_t i = 4; i < 20; i += 4)
                    put32(client, out + i, get32(sender, event + i));
                for (size_t i = 20; i < 30; i += 2)
                    put16(client, out + i, get16(sender, event + i));
            } else if (type == X11_SHM_EVENT) {
                put32(client, out + 4, get32(sender, event + 4));
                put16(client, out + 8, get16(sender, event + 8));
                put32(client, out + 12, get32(sender, event + 12));
                put32(client, out + 16, get32(sender, event + 16));
            } else if (type == SelectionNotify) {
                for (size_t i = 4; i < 24; i += 4)
                    put32(client, out + i, get32(sender, event + i));
            } else if (type == ConfigureNotify) {
                for (size_t i = 4; i < 16; i += 4)
                    put32(client, out + i, get32(sender, event + i));
                for (size_t i = 16; i < 26; i += 2)
                    put16(client, out + i, get16(sender, event + i));
            } else {
                put32(client, out + 4, get32(sender, event + 4));
                put32(client, out + 8, get32(sender, event + 8));
                if (event[1] == 16) {
                    for (size_t i = 12; i < 32; i += 2)
                        put16(client, out + i, get16(sender, event + i));
                } else if (event[1] == 32) {
                    for (size_t i = 12; i < 32; i += 4)
                        put32(client, out + i, get32(sender, event + i));
                }
            }
        }
        if (delivered || !mask || !in[1] || !window)
            return;
        window = window->parent;
    }
}

static void convert_selection(struct x11_client *client)
{
    const uint8_t *in = client->input;
    uint32_t requestor = get32(client, in + 4);
    uint32_t selection = get32(client, in + 8), target = get32(client, in + 12);
    uint32_t property = get32(client, in + 16), time = get32(client, in + 20);
    if (requestor != X11_ROOT && !find_window(client->server, requestor)) {
        request_error(client, X_ConvertSelection, BadWindow, requestor);
        return;
    }
    uint32_t atoms[] = {selection, target, property};
    for (unsigned i = 0; i < 3; ++i) {
        if (!(i == 2 && !property) && !x11_atom_exists(&client->server->atoms, atoms[i])) {
            request_error(client, X_ConvertSelection, BadAtom, atoms[i]);
            return;
        }
    }
    for (size_t i = 0; i < 64; ++i) {
        struct x11_selection *entry = &client->server->selections[i];
        if (entry->atom != selection || !entry->owner || !entry->client)
            continue;
        uint8_t *out = queue_event(entry->client, SelectionRequest);
        if (out) {
            put32(entry->client, out + 4, time);
            put32(entry->client, out + 8, entry->owner->id);
            put32(entry->client, out + 12, requestor);
            put32(entry->client, out + 16, selection);
            put32(entry->client, out + 20, target);
            put32(entry->client, out + 24, property);
            return;
        }
        break;
    }
    if (clip_convert(client, selection, requestor, target, property, time)) return;
    uint8_t *out = queue_event(client, SelectionNotify);
    if (out) {
        put32(client, out + 4, time);
        put32(client, out + 8, requestor);
        put32(client, out + 12, selection);
        put32(client, out + 16, target);
    }
}

static void selection_request(struct x11_client *client, uint8_t opcode)
{
    const uint8_t *in = client->input;
    uint32_t atom = get32(client, in + (opcode == X_GetSelectionOwner ? 4 : 8));
    if (!x11_atom_exists(&client->server->atoms, atom)) {
        request_error(client, opcode, BadAtom, atom);
        return;
    }
    struct x11_selection *selection = NULL, *empty = NULL;
    for (size_t i = 0; i < 64; ++i) {
        struct x11_selection *entry = &client->server->selections[i];
        if (entry->atom == atom) {
            selection = entry;
            break;
        }
        if (!entry->atom && !empty)
            empty = entry;
    }
    if (opcode == X_GetSelectionOwner) {
        uint8_t *out = packet(client, 1);
        if (selection && selection->owner)
            put32(client, out + 8, selection->owner->id);
        else if (selection == &client->server->selections[CLIP_DRAG] &&
                 client->server->clips->xdnd.exported)
            put32(client, out + 8, client->server->clips->xdnd.source->id);
        else if (selection && (selection == client->server->selections ||
                 selection == client->server->selections + 1) &&
                 clip_types(&client->server->clips->channels[selection == client->server->selections + 1]))
            put32(client, out + 8, X11_ROOT);
        return;
    }

    uint32_t id = get32(client, in + 4);
    struct x11_window *window = find_window(client->server, id);
    if (id && !window) {
        request_error(client, opcode, BadWindow, id);
        return;
    }
    struct timespec clock = {0};
    clock_gettime(CLOCK_MONOTONIC, &clock);
    uint32_t now = (uint64_t)clock.tv_sec * 1000 + clock.tv_nsec / 1000000;
    uint32_t time = get32(client, in + 12);
    if (!time)
        time = now;
    if ((int32_t)(time - now) > 0 ||
        (selection && (int32_t)(time - selection->time) < 0))
        return;
    if (!selection)
        selection = empty;
    if (!selection) {
        request_error(client, opcode, BadAlloc, 0);
        return;
    }
    struct x11_client *previous = selection->client;
    if (previous && (previous != client || selection->owner != window)) {
        uint8_t *out = queue_event(previous, SelectionClear);
        if (out) {
            put32(previous, out + 4, time);
            put32(previous, out + 8, selection->owner->id);
            put32(previous, out + 12, atom);
        }
    }
    *selection = (struct x11_selection){window, window ? client : NULL, atom, time};
    clip_owner_changed(client->server, selection);
}

static void pointer_grab_request(struct x11_client *client, uint8_t opcode, const uint8_t *in)
{
    struct x12_server *server = client->server->compositor;
    if (opcode == X_UngrabPointer) {
        struct wl_list pending;
        wl_list_init(&pending);
        struct x11_window *sync = client->server->sync_pointer_grab;
        if (sync && client->server->sync_pointer_owner == client &&
            !client->server->keyboard_pointer_freeze) {
            uint32_t time = get32(client, in + 4);
            if (!time)
                time = (uint32_t)monotonic_ms();
            if ((int32_t)(time - client->server->sync_pointer_time) < 0 ||
                (int32_t)(time - (uint32_t)monotonic_ms()) > 0)
                return;
            wl_list_insert_list(&pending, &client->server->frozen_pointer_events);
            wl_list_init(&client->server->frozen_pointer_events);
            client->server->frozen_pointer_count = 0;
        }
        struct x11_window *window;
        wl_list_for_each(window, &client->server->windows, link) {
            if (window->active_grab.client == client)
                release_pointer_grab(window);
        }
        if (client->server->root_grab_window->active_grab.client == client)
            release_pointer_grab(client->server->root_grab_window);
        drain_pointer_events(client->server, &pending);
        if (!server->nested_wayland)
            x12_pointer_recheck(server, monotonic_ms());
        return;
    }
    uint32_t id = get32(client, in + 4);
    bool root = id == X11_ROOT;
    struct x11_window *window = root ? client->server->root_grab_window :
                                      find_window(client->server, id);
    if (!window) {
        request_error(client, opcode, BadWindow, id);
        return;
    }
    if (in[1] > 1 || in[10] > GrabModeAsync || in[11] > GrabModeAsync) {
        request_error(client, opcode, BadValue, 0);
        return;
    }
    uint32_t confine = get32(client, in + 12), cursor = get32(client, in + 16);
    if (client->server->debug)
        fprintf(stderr, "x12: GrabPointer window=%#x client=%u mask=%#x owner=%u modes=%u/%u confine=%#x\n",
                id, client->slot, get16(client, in + 8), in[1], in[10], in[11], confine);
    if (cursor && !find_cursor(client->server, cursor)) {
        request_error(client, opcode, BadCursor, cursor);
        return;
    }
    struct wlr_seat *seat = server->seat;
    bool exported = x12_export_ready(client->server->export);
    if (confine && confine != X11_ROOT && !find_window(client->server, confine)) {
        request_error(client, opcode, BadWindow, confine);
        return;
    }
    if (!exported && server->constraint) {
        packet(client, 1)[1] = AlreadyGrabbed;
        return;
    }
    if (in[11] != GrabModeAsync ||
        (exported && confine && confine != X11_ROOT &&
         (confine != id || window->parent || window->input_only || window->override_redirect ||
          window->wayland || !x12_export_can_confine(client->server->export))) ||
        (!exported && (seat->pointer_state.button_count || x12_pointer_grabbed(seat)))) {
        packet(client, 1)[1] = GrabFrozen;
        return;
    }
    struct wlr_box box;
    if ((!root && !window_viewable(window)) ||
        (confine && !confinement_box(client->server, confine, &box))) {
        packet(client, 1)[1] = GrabNotViewable;
        return;
    }
    struct x11_window *previous = exported ? client->server->export_pointer_grab : NULL;
    if (!exported && server->pointer_grab)
        previous = wl_container_of(server->pointer_grab, previous, view);
    if (previous) {
        if (previous->active_grab.client && previous->active_grab.client != client) {
            packet(client, 1)[1] = AlreadyGrabbed;
            return;
        }
        if (previous != window) {
            /* Transfer queued motion/release to i3's explicit drag grab. */
            if (client->server->sync_pointer_grab == previous)
                client->server->sync_pointer_grab = window;
            release_pointer_grab(previous);
        }
    }
    window->active_grab = (struct x11_button_grab){
        .client = client, .mask = get16(client, in + 8), .owner_events = in[1],
        .confine = confine,
    };
    window->view.explicit_pointer_grab = true;
    window->view.grab_cursor_name = cursor ? find_cursor(client->server, cursor)->name : NULL;
    if (exported) {
        client->server->export_pointer_grab = window;
        x12_export_schedule(client->server->export);
    } else {
        server->pointer_grab = &window->view;
        x12_x11_constrain_pointer(server);
        x12_update_cursor(server);
    }
    packet(client, 1)[1] = GrabSuccess;
    if (in[10] == GrabModeSync || client->server->sync_pointer_grab == window) {
        client->server->sync_pointer_grab = window;
        client->server->sync_pointer_owner = client;
        client->server->keyboard_pointer_freeze = false;
        client->server->sync_pointer_time = get32(client, in + 20);
        if (!client->server->sync_pointer_time)
            client->server->sync_pointer_time = (uint32_t)monotonic_ms();
        client->server->pointer_freeze_on_button = false;
        client->server->pointer_frozen = in[10] == GrabModeSync;
        drain_pointer_events(client->server, &client->server->frozen_pointer_events);
        if (!client->server->pointer_frozen) {
            client->server->sync_pointer_grab = NULL;
            client->server->sync_pointer_owner = NULL;
        }
    }
}

static void keyboard_grab_request(struct x11_client *client, uint8_t opcode, const uint8_t *in)
{
    struct x12_x11 *server = client->server;
    struct timespec clock = {0};
    clock_gettime(CLOCK_MONOTONIC, &clock);
    uint32_t now = (uint64_t)clock.tv_sec * 1000 + clock.tv_nsec / 1000000;
    uint32_t time = get32(client, in + (opcode == X_GrabKeyboard ? 8 : 4));
    if (!time)
        time = now;
    bool valid_time = (int32_t)(time - now) <= 0 &&
        (!server->keyboard_grab_time || (int32_t)(time - server->keyboard_grab_time) >= 0);
    if (opcode == X_UngrabKeyboard) {
        if (valid_time && server->keyboard_grab_owner == client) {
            if (server->keyboard_pointer_freeze) {
                server->keyboard_pointer_freeze = false;
                server->pointer_frozen = false;
                server->pointer_freeze_on_button = false;
                server->sync_pointer_grab = NULL;
                server->sync_pointer_owner = NULL;
                drain_pointer_events(server, &server->frozen_pointer_events);
            }
            release_keyboard_grab(server);
        }
        return;
    }
    uint32_t id = get32(client, in + 4);
    struct x11_window *window = find_window(server, id);
    if (in[1] > 1 || in[12] > GrabModeAsync || in[13] > GrabModeAsync) {
        request_error(client, opcode, BadValue, 0);
        return;
    }
    if (!window && id != X11_ROOT) {
        request_error(client, opcode, BadWindow, id);
        return;
    }

    struct x11_window *destination = window;
    if (id == X11_ROOT) {
        destination = server->root_grab_window;
        struct x12_window *focused = server->compositor->focused;
        if (focused && focused->x11_proxy)
            destination = focused->x11_proxy;
        else if (focused && focused->input == window_input)
            destination = wl_container_of(focused, destination, view);
    }

    uint8_t status;
    if (!valid_time)
        status = GrabInvalidTime;
    else if (server->keyboard_grab_owner && server->keyboard_grab_owner != client)
        status = AlreadyGrabbed;
    else if (window && !window_viewable(window))
        status = GrabNotViewable;
    else if (!destination || in[13] != GrabModeAsync ||
             server->compositor->seat->keyboard_state.grab !=
                 server->compositor->seat->keyboard_state.default_grab)
        status = GrabFrozen;
    else {
        server->keyboard_grab_owner = client;
        x12_export_schedule(server->export);
        server->keyboard_grab_time = time;
        server->keyboard_grab_window = id;
        server->xi_keyboard_events = 0;
        server->keyboard_grab_keycode = 0;
        server->keyboard_passive_grab = false;
        server->compositor->keyboard_grab = &destination->view;
        if (in[12] == GrabModeSync && !server->sync_pointer_grab) {
            server->sync_pointer_grab = destination;
            server->sync_pointer_owner = client;
            server->sync_pointer_time = time;
            server->keyboard_pointer_freeze = true;
            server->pointer_frozen = true;
        }
        status = GrabSuccess;
    }
    if (server->debug)
        fprintf(stderr, "x12: GrabKeyboard window=%#x client=%u status=%u\n",
                id, client->slot, status);
    packet(client, 1)[1] = status;
}

/* Multiple outputs share one read-only logical X11 screen. */
static void randr_modes(struct x12_x11 *server, struct x12_modes *modes)
{
    x12_output_modes(server->compositor, modes);
    if (!modes->count)
        x12_mode_add(modes, (struct x12_mode){server->width, server->height, 60000});
}

/* Keep the media stream counter continuous across refresh rate changes.
 * UST is in microseconds, RandR rates in millihertz. */
static uint64_t present_msc(struct x12_x11 *server, uint64_t ust)
{
    uint64_t elapsed = ust - server->msc_epoch;
    return server->msc_base + elapsed / 1000000000 * server->refresh +
        (elapsed % 1000000000) * server->refresh / 1000000000;
}

static void layout_changed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_x11 *server = wl_container_of(listener, server, layout_change);
    struct wlr_box box;
    x12_layout_box(&server->compositor->layout, NULL, &box);
    struct x12_modes modes;
    x12_output_modes(server->compositor, &modes);
    uint32_t refresh = modes.count ? modes.items[modes.current].refresh : 60000;
    struct x11_window *window;
    wl_list_for_each(window, &server->windows, link)
        if (window->mapped && window->override_redirect) place_menu(window);
    if (server->root_grab_window && server->root_grab_window->content)
        wlr_scene_node_set_position(&server->root_grab_window->content->node, box.x, box.y);
    bool resized = box.width != server->width || box.height != server->height;
    if (box.width <= 0 || box.height <= 0 || box.width > UINT16_MAX ||
        box.height > UINT16_MAX || (!resized && refresh == server->refresh))
        return;

    if (resized)
        clear_outline(server);
    uint64_t ust = monotonic_ns() / 1000;
    server->msc_base = present_msc(server, ust);
    server->msc_epoch = ust;
    server->refresh = refresh;
    server->width = box.width;
    server->height = box.height;
    if (resized && server->root_grab_window) {
        server->root_grab_window->width = box.width;
        server->root_grab_window->height = box.height;
        if (server->root_grab_window->content)
            paint_root(server, (struct wlr_box){0, 0, box.width, box.height});
    }
    /* Preserve 96 DPI across changes to the logical output size. */
    server->mm_width = (box.width * 254 + 480) / 960;
    server->mm_height = (box.height * 254 + 480) / 960;
    server->config_time = monotonic_ms();
    if (!server->visibility_idle)
        server->visibility_idle = wl_event_loop_add_idle(server->loop, refresh_window_visibility, server);

    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link) {
        uint8_t *out;
        if (resized && (client->root_events & StructureNotifyMask) && (out = queue_event(client, ConfigureNotify))) {
            put32(client, out + 4, X11_ROOT);
            put32(client, out + 8, X11_ROOT);
            put16(client, out + 20, server->width);
            put16(client, out + 22, server->height);
        }
        if ((client->randr_mask & RRScreenChangeNotifyMask) &&
            (out = queue_event(client, X11_RANDR_EVENT + RRScreenChangeNotify))) {
            out[1] = RR_Rotate_0;
            put32(client, out + 4, server->config_time);
            put32(client, out + 8, server->config_time);
            put32(client, out + 12, X11_ROOT);
            put32(client, out + 16, client->randr_window);
            put16(client, out + 24, server->width);
            put16(client, out + 26, server->height);
            put16(client, out + 28, server->mm_width);
            put16(client, out + 30, server->mm_height);
        }
    }
}

static void randr_request(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    const uint8_t minor = in[1];
    struct x12_x11 *server = client->server;
    struct x12_modes modes;
    randr_modes(server, &modes);
    size_t output_len = strlen(modes.name);
    enum { crtc = 0x103, connector = 0x104, mode_id = 0x200, gamma_size = 256 };
    unsigned size_index[X12_MODE_LIMIT], first[X12_MODE_LIMIT], sizes = 0;
    unsigned min_w = UINT16_MAX, min_h = UINT16_MAX, max_w = 0, max_h = 0;
    size_t names_len = 0;
    for (unsigned i = 0; i < modes.count; i++) {
        struct x12_mode m = modes.items[i];
        if (m.width < min_w) min_w = m.width;
        if (m.height < min_h) min_h = m.height;
        if (m.width > max_w) max_w = m.width;
        if (m.height > max_h) max_h = m.height;
        names_len += snprintf(NULL, 0, "%ux%u", m.width, m.height);
        unsigned j = 0;
        while (j < sizes && (modes.items[first[j]].width != m.width ||
                             modes.items[first[j]].height != m.height))
            j++;
        if (j == sizes)
            first[sizes++] = i;
        size_index[i] = j;
    }
    size_t expected, extra = 0;
    uint32_t resource = X11_ROOT;

    switch (minor) {
    case X_RRQueryVersion: expected = 12; break;
    case X_RRSelectInput: expected = 12; break;
    case X_RRGetScreenInfo: expected = 8; extra = padded(10 * sizes + 2 * modes.count); break;
    case X_RRSetScreenConfig: expected = size == 20 ? 20 : 24; break;
    case X_RRSetScreenSize: expected = 20; break;
    case X_RRSetCrtcConfig: expected = size == 28 ? 28 : 32; resource = crtc; break;
    case X_RRGetScreenSizeRange:
    case X_RRGetOutputPrimary: expected = 8; break;
    case X_RRGetScreenResources:
    case X_RRGetScreenResourcesCurrent: expected = 8; extra = 8 + 32 * modes.count + padded(names_len); break;
    case X_RRGetCrtcGammaSize: expected = 8; resource = crtc; break;
    case X_RRGetCrtcGamma:
        expected = 8; extra = 3 * gamma_size * 2; resource = crtc; break;
    case X_RRGetPanning: expected = 8; extra = 4; resource = crtc; break;
    case X_RRGetCrtcTransform: expected = 8; extra = 64; resource = crtc; break;
    case X_RRGetCrtcInfo: expected = 12; extra = 8; resource = crtc; break;
    case X_RRGetOutputInfo: expected = 12; extra = 8 + 4 * modes.count + padded(output_len); resource = connector; break;
    case X_RRListOutputProperties: expected = 8; resource = connector; break;
    case X_RRGetOutputProperty: expected = 28; resource = connector; break;
    default:
        request_error(client, X11_RANDR, BadRequest, 0);
        goto error;
    }
    if (size != expected) {
        request_error(client, X11_RANDR, BadLength, 0);
        goto error;
    }
    uint32_t id = get32(client, in + 4);
    if (minor != X_RRQueryVersion && id != resource &&
        !(resource == X11_ROOT && find_window(client->server, id))) {
        int code = resource == crtc ? X11_RANDR_ERROR + BadRRCrtc :
                   resource == connector ? X11_RANDR_ERROR + BadRROutput : BadWindow;
        request_error(client, X11_RANDR, code, id);
        goto error;
    }
    if (minor == X_RRSelectInput) {
        uint16_t mask = get16(client, in + 8);
        if (mask & ~0x0f) {
            request_error(client, X11_RANDR, BadValue, mask);
            goto error;
        }
        client->randr_window = id;
        client->randr_mask = mask;
        return;
    }

    if (minor == X_RRSetScreenSize) {
        /* xrandr resizes the framebuffer before enabling the new CRTC.
         * Commit both together so a rejected mode keeps the old screen. */
        for (unsigned i = 0; i < modes.count; i++)
            if (modes.items[i].width == get16(client, in + 8) &&
                modes.items[i].height == get16(client, in + 10))
                return;
        request_error(client, X11_RANDR, BadMatch, id);
        goto error;
    }
    if (minor == X_RRSetCrtcConfig || minor == X_RRSetScreenConfig) {
        unsigned index = modes.count;
        if (minor == X_RRSetCrtcConfig) {
            uint32_t requested = get32(client, in + 20);
            /* Shrinking via xrandr temporarily detaches the old CRTC. */
            if (size == 28 && requested == None)
                index = modes.current;
            if (size == 32 && get32(client, in + 28) == connector &&
                get16(client, in + 24) == RR_Rotate_0 && !get32(client, in + 16))
                index = requested - mode_id;
        } else if (get16(client, in + 18) == RR_Rotate_0) {
            unsigned rate = size == 24 ? get16(client, in + 20) : 0;
            for (unsigned i = 0; i < modes.count; i++) {
                if (size_index[i] == get16(client, in + 16) &&
                    (!rate || rate == (modes.items[i].refresh + 500) / 1000)) {
                    index = i;
                    break;
                }
            }
        }
        /* The synchronous commit can append notifications to this reply. */
        uint8_t *reply = packet(client, 1);
        uint32_t config = get32(client, in + 12);
        if (config && config != server->config_time)
            reply[1] = RRSetConfigInvalidConfigTime;
        else if (index >= modes.count || (index != modes.current &&
                 !x12_output_set_mode(server->compositor, modes.items[index])))
            reply[1] = RRSetConfigFailed;
        else
            layout_changed(&server->layout_change, NULL);
        put32(client, reply + 8, server->config_time);
        if (minor == X_RRSetScreenConfig) {
            put32(client, reply + 12, server->config_time);
            put32(client, reply + 16, X11_ROOT);
        }
        return;
    }

    if (minor == X_RRGetOutputProperty) {
        uint32_t property = get32(client, in + 8);
        uint32_t type = get32(client, in + 12);
        if (!x11_atom_exists(&server->atoms, property) ||
            (type && !x11_atom_exists(&server->atoms, type))) {
            request_error(client, X11_RANDR, BadAtom,
                          !x11_atom_exists(&server->atoms, property) ? property : type);
            goto error;
        }
        if (in[24] > 1 || in[25] > 1) {
            request_error(client, X11_RANDR, BadValue, in[24] > 1 ? in[24] : in[25]);
            goto error;
        }
        /* No connector properties are exposed. */
    }

    uint8_t *out = packet(client, 1);
    memset(out + 32, 0, extra);
    client->output_size += extra;
    put32(client, out + 4, extra / 4);
    switch (minor) {
    case X_RRQueryVersion: {
        uint32_t requested = get32(client, in + 8);
        put32(client, out + 8, 1);
        put32(client, out + 12, id == 1 && requested < 3 ? requested : 3);
        break;
    }
    case X_RRGetScreenInfo: {
        out[1] = RR_Rotate_0;
        put32(client, out + 8, X11_ROOT);
        put32(client, out + 12, server->config_time);
        put32(client, out + 16, server->config_time);
        put16(client, out + 20, sizes);
        put16(client, out + 22, size_index[modes.current]);
        put16(client, out + 24, RR_Rotate_0);
        put16(client, out + 26, (modes.items[modes.current].refresh + 500) / 1000);
        put16(client, out + 28, sizes + modes.count);
        uint8_t *rates = out + 32 + 8 * sizes;
        for (unsigned i = 0; i < sizes; i++) {
            struct x12_mode m = modes.items[first[i]];
            uint8_t *entry = out + 32 + 8 * i;
            put16(client, entry, m.width);
            put16(client, entry + 2, m.height);
            put16(client, entry + 4, (m.width * 254 + 480) / 960);
            put16(client, entry + 6, (m.height * 254 + 480) / 960);
            uint8_t *count = rates;
            rates += 2;
            for (unsigned j = 0; j < modes.count; j++) {
                if (size_index[j] != i)
                    continue;
                put16(client, rates, (modes.items[j].refresh + 500) / 1000);
                rates += 2;
            }
            put16(client, count, (rates - count) / 2 - 1);
        }
        break;
    }
    case X_RRGetScreenSizeRange:
        put16(client, out + 8, min_w);
        put16(client, out + 10, min_h);
        put16(client, out + 12, max_w);
        put16(client, out + 14, max_h);
        break;
    case X_RRGetScreenResources:
    case X_RRGetScreenResourcesCurrent: {
        put32(client, out + 8, server->config_time);
        put32(client, out + 12, server->config_time);
        put16(client, out + 16, 1);
        put16(client, out + 18, 1);
        put16(client, out + 20, modes.count);
        put16(client, out + 22, names_len);
        put32(client, out + 32, crtc);
        put32(client, out + 36, connector);
        uint8_t *names = out + 40 + 32 * modes.count;
        for (unsigned i = 0; i < modes.count; i++) {
            struct x12_mode m = modes.items[i];
            uint8_t *entry = out + 40 + 32 * i;
            char name[12];
            size_t len = snprintf(name, sizeof(name), "%ux%u", m.width, m.height);
            put32(client, entry, mode_id + i);
            put16(client, entry + 4, m.width);
            put16(client, entry + 6, m.height);
            /* Vulkan supplies visible dimensions and mHz, no blanking timings. */
            uint64_t clock = ((uint64_t)m.width * m.height * m.refresh + 500) / 1000;
            put32(client, entry + 8, clock > UINT32_MAX ? 0 : clock);
            put16(client, entry + 16, m.width);
            put16(client, entry + 24, m.height);
            put16(client, entry + 26, len);
            memcpy(names, name, len);
            names += len;
        }
        break;
    }
    case X_RRGetCrtcGamma:
        for (unsigned channel = 0; channel < 3; ++channel)
            for (unsigned i = 0; i < gamma_size; ++i)
                put16(client, out + 32 + 2 * (channel * gamma_size + i), i * 257);
        /* fall through */
    case X_RRGetCrtcGammaSize:
        put16(client, out + 8, gamma_size);
        break;
    case X_RRGetPanning:
        put32(client, out + 8, server->config_time);
        break;
    case X_RRGetCrtcTransform:
        for (unsigned i = 0; i < 3; ++i) {
            put32(client, out + 8 + 16 * i, 1u << 16);
            put32(client, out + 48 + 16 * i, 1u << 16);
        }
        break;
    case X_RRGetCrtcInfo:
        put32(client, out + 8, server->config_time);
        put16(client, out + 16, server->width);
        put16(client, out + 18, server->height);
        put32(client, out + 20, mode_id + modes.current);
        put16(client, out + 24, RR_Rotate_0);
        put16(client, out + 26, RR_Rotate_0);
        put16(client, out + 28, 1);
        put16(client, out + 30, 1);
        put32(client, out + 32, connector);
        put32(client, out + 36, connector);
        break;
    case X_RRGetOutputInfo:
        put32(client, out + 8, server->config_time);
        put32(client, out + 12, crtc);
        put32(client, out + 16, server->mm_width);
        put32(client, out + 20, server->mm_height);
        out[24] = RR_Connected;
        put16(client, out + 26, 1);
        put16(client, out + 28, modes.count);
        put16(client, out + 30, 1);
        put16(client, out + 34, output_len);
        put32(client, out + 36, crtc);
        for (unsigned i = 0; i < modes.count; i++) {
            unsigned index = i == 0 ? modes.preferred : i == modes.preferred ? 0 : i;
            put32(client, out + 40 + i * 4, mode_id + index);
        }
        memcpy(out + 40 + 4 * modes.count, modes.name, output_len);
        break;
    case X_RRGetOutputPrimary:
        put32(client, out + 8, connector);
        break;
    }
    return;

error:
    put16(client, client->output + 8, minor);
}

static int64_t sync_get_value(const struct x11_client *client, const uint8_t *data)
{
    return (int64_t)((uint64_t)get32(client, data) << 32 | get32(client, data + 4));
}

static void sync_put_value(const struct x11_client *client, uint8_t *data, int64_t value)
{
    put32(client, data, (uint64_t)value >> 32);
    put32(client, data + 4, (uint32_t)value);
}

static void sync_error(struct x11_client *client, uint8_t error, uint32_t value)
{
    request_error(client, X11_SYNC, error, value);
    put16(client, client->output + 8, client->input[1]);
}

static void sync_alarm_notify(struct x12_x11 *server, const struct x11_sync_alarm *alarm,
                              int64_t counter_value, int64_t threshold)
{
    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link) {
        if (!alarm->event_clients[client->slot])
            continue;
        uint8_t *out = queue_event(client, X11_SYNC_EVENT + XSyncAlarmNotify);
        if (!out)
            continue;
        out[1] = XSyncAlarmNotify;
        put32(client, out + 4, alarm->id);
        sync_put_value(client, out + 8, counter_value);
        sync_put_value(client, out + 16, threshold);
        put32(client, out + 24, monotonic_ms());
        out[28] = alarm->state;
    }
}

static void sync_alarm_evaluate(struct x12_x11 *server, struct x11_sync_alarm *alarm,
                                int64_t previous, int64_t value)
{
    if (alarm->state != XSyncAlarmActive)
        return;
    int64_t threshold = alarm->threshold;
    bool positive = alarm->test_type == XSyncPositiveComparison ||
                    alarm->test_type == XSyncPositiveTransition;
    bool comparison = alarm->test_type == XSyncPositiveComparison ||
                      alarm->test_type == XSyncNegativeComparison;
    bool reached = positive ? value >= threshold : value <= threshold;
    bool crossed = positive ? previous < threshold : previous > threshold;
    if (!reached || (!comparison && !crossed))
        return;

    if (!alarm->delta) {
        if (comparison)
            alarm->state = XSyncAlarmInactive;
    } else {
        /* Advance a repeating alarm past the current value without looping
         * once per increment when a counter jumps by a large amount. */
        uint64_t distance = positive ? (uint64_t)value - (uint64_t)threshold :
                                      (uint64_t)threshold - (uint64_t)value;
        uint64_t step = positive ? (uint64_t)alarm->delta : 0 - (uint64_t)alarm->delta;
        uint64_t remaining = step - distance % step;
        uint64_t room = positive ? (uint64_t)INT64_MAX - (uint64_t)value :
                                  (uint64_t)value - (uint64_t)INT64_MIN;
        if (remaining > room)
            alarm->state = XSyncAlarmInactive;
        else
            alarm->threshold = (int64_t)(positive ? (uint64_t)value + remaining :
                                                   (uint64_t)value - remaining);
    }
    sync_alarm_notify(server, alarm, value, threshold);
}

static void sync_counter_destroy(struct x12_x11 *server, struct x11_sync_counter *counter)
{
    for (size_t i = 0; i < X11_MAX_SYNC_OBJECTS; ++i) {
        struct x11_sync_alarm *alarm = &server->sync_alarms[i];
        if (alarm->id && alarm->counter == counter->id) {
            alarm->state = XSyncAlarmInactive;
            alarm->counter = None;
            sync_alarm_notify(server, alarm, counter->value, alarm->threshold);
        }
    }
    *counter = (struct x11_sync_counter){0};
}

static void sync_alarm_destroy(struct x12_x11 *server, struct x11_sync_alarm *alarm)
{
    struct x11_sync_counter *counter = sync_find_counter(server, alarm->counter);
    alarm->state = XSyncAlarmDestroyed;
    sync_alarm_notify(server, alarm, counter ? counter->value : 0, alarm->threshold);
    *alarm = (struct x11_sync_alarm){0};
}

static void sync_fence_wake(struct x12_x11 *server, uint32_t id)
{
    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link) {
        for (size_t i = 0; i < client->sync_wait_count; ++i) {
            if (client->sync_wait_fences[i] != id)
                continue;
            free(client->sync_wait_fences);
            client->sync_wait_fences = NULL;
            client->sync_wait_count = 0;
            update_client_interest(client);
            break;
        }
    }
}

static void sync_fence_destroy(struct x12_x11 *server, struct x11_sync_fence *fence)
{
    sync_fence_wake(server, fence->id);
    *fence = (struct x11_sync_fence){0};
}

static void sync_client_destroy(struct x11_client *client)
{
    struct x12_x11 *server = client->server;
    free(client->sync_wait_fences);
    client->sync_wait_fences = NULL;
    client->sync_wait_count = 0;
    for (size_t i = 0; i < X11_MAX_SYNC_OBJECTS; ++i) {
        if (server->sync_fences[i].owner == client)
            sync_fence_destroy(server, &server->sync_fences[i]);
        struct x11_sync_alarm *alarm = &server->sync_alarms[i];
        alarm->event_clients[client->slot] = false;
        if (alarm->owner == client)
            sync_alarm_destroy(server, alarm);
    }
    for (size_t i = 0; i < X11_MAX_SYNC_OBJECTS; ++i) {
        if (server->sync_counters[i].owner == client)
            sync_counter_destroy(server, &server->sync_counters[i]);
    }
}

static void sync_change_alarm(struct x11_client *client, size_t size, bool create)
{
    struct x12_x11 *server = client->server;
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4), mask = get32(client, in + 8);
    const uint32_t supported = XSyncCACounter | XSyncCAValueType | XSyncCAValue |
                               XSyncCATestType | XSyncCADelta | XSyncCAEvents;
    if (mask & ~supported) {
        sync_error(client, BadValue, mask);
        return;
    }
    unsigned words = 0;
    for (uint32_t bits = mask; bits; bits &= bits - 1)
        words++;
    if (mask & XSyncCAValue) words++;
    if (mask & XSyncCADelta) words++;
    if (size != 12 + 4 * words) {
        sync_error(client, BadLength, 0);
        return;
    }
    struct x11_sync_alarm *alarm = sync_find_alarm(server, id);
    if (create) {
        if (!resource_id_available(client, id)) {
            sync_error(client, BadIDChoice, id);
            return;
        }
        for (size_t i = 0; i < X11_MAX_SYNC_OBJECTS; ++i) {
            if (!server->sync_alarms[i].id) {
                alarm = &server->sync_alarms[i];
                break;
            }
        }
    }
    if (!alarm) {
        sync_error(client, create ? BadAlloc : X11_SYNC_ERROR + XSyncBadAlarm, id);
        return;
    }
    struct x11_sync_alarm updated = create ? (struct x11_sync_alarm){
        .id = id, .owner = client, .delta = 1, .test_type = XSyncPositiveComparison,
    } : *alarm;
    if (create)
        updated.event_clients[client->slot] = true;
    size_t offset = 12;
    if (mask & XSyncCACounter) {
        updated.counter = get32(client, in + offset); offset += 4;
    }
    if (mask & XSyncCAValueType) {
        updated.value_type = get32(client, in + offset); offset += 4;
    }
    if (mask & XSyncCAValue) {
        updated.wait_value = sync_get_value(client, in + offset); offset += 8;
    }
    if (mask & XSyncCATestType) {
        updated.test_type = get32(client, in + offset); offset += 4;
    }
    if (mask & XSyncCADelta) {
        updated.delta = sync_get_value(client, in + offset); offset += 8;
    }
    if (mask & XSyncCAEvents) {
        uint32_t events = get32(client, in + offset);
        if (events > 1) {
            sync_error(client, BadValue, events);
            return;
        }
        updated.event_clients[client->slot] = events != 0;
    }
    struct x11_sync_counter *counter = sync_find_counter(server, updated.counter);
    if (updated.counter && !counter) {
        sync_error(client, X11_SYNC_ERROR + XSyncBadCounter, updated.counter);
        return;
    }
    if (updated.value_type > XSyncRelative || updated.test_type > XSyncNegativeComparison) {
        sync_error(client, BadValue, updated.value_type > XSyncRelative ? updated.value_type : updated.test_type);
        return;
    }
    bool positive = updated.test_type == XSyncPositiveComparison ||
                    updated.test_type == XSyncPositiveTransition;
    if ((positive && updated.delta < 0) || (!positive && updated.delta > 0)) {
        sync_error(client, BadMatch, id);
        return;
    }
    if (create || mask & (XSyncCAValue | XSyncCAValueType | XSyncCACounter)) {
        updated.threshold = updated.wait_value;
        if (updated.value_type == XSyncRelative && counter &&
            __builtin_add_overflow(counter->value, updated.wait_value, &updated.threshold)) {
            sync_error(client, BadValue, id);
            return;
        }
    }
    updated.state = counter ? XSyncAlarmActive : XSyncAlarmInactive;
    *alarm = updated;
    if (counter)
        sync_alarm_evaluate(server, alarm, counter->value, counter->value);
}

static void sync_request(struct x11_client *client, size_t size)
{
    struct x12_x11 *server = client->server;
    const uint8_t *in = client->input;
    uint32_t id = size >= 8 ? get32(client, in + 4) : 0;
    struct x11_sync_counter *counter = sync_find_counter(server, id);
    struct x11_sync_alarm *alarm = sync_find_alarm(server, id);
    uint8_t *out;
    switch (in[1]) {
    case X_SyncInitialize:
        if (size != 8) break;
        out = packet(client, 1);
        out[8] = 3;
        out[9] = 1;
        return;
    case X_SyncListSystemCounters:
        if (size != 4) break;
        packet(client, 1);
        return;
    case X_SyncCreateCounter:
        if (size != 16) break;
        if (!resource_id_available(client, id)) {
            sync_error(client, BadIDChoice, id);
            return;
        }
        for (size_t i = 0; i < X11_MAX_SYNC_OBJECTS; ++i) {
            if (!server->sync_counters[i].id) {
                server->sync_counters[i] = (struct x11_sync_counter){
                    .id = id, .owner = client, .value = sync_get_value(client, in + 8),
                };
                return;
            }
        }
        sync_error(client, BadAlloc, id);
        return;
    case X_SyncSetCounter:
    case X_SyncChangeCounter:
        if (size != 16) break;
        if (!counter) {
            sync_error(client, X11_SYNC_ERROR + XSyncBadCounter, id);
            return;
        }
        {
            int64_t previous = counter->value, value = sync_get_value(client, in + 8);
            if (in[1] == X_SyncChangeCounter && __builtin_add_overflow(previous, value, &value)) {
                sync_error(client, BadValue, id);
                return;
            }
            counter->value = value;
            for (size_t i = 0; i < X11_MAX_SYNC_OBJECTS; ++i) {
                struct x11_sync_alarm *candidate = &server->sync_alarms[i];
                if (candidate->id && candidate->counter == id)
                    sync_alarm_evaluate(server, candidate, previous, value);
            }
        }
        return;
    case X_SyncQueryCounter:
    case X_SyncDestroyCounter:
        if (size != 8) break;
        if (!counter) {
            sync_error(client, X11_SYNC_ERROR + XSyncBadCounter, id);
            return;
        }
        if (in[1] == X_SyncDestroyCounter)
            sync_counter_destroy(server, counter);
        else
            sync_put_value(client, packet(client, 1) + 8, counter->value);
        return;
    case X_SyncCreateAlarm:
    case X_SyncChangeAlarm:
        if (size < 12) break;
        sync_change_alarm(client, size, in[1] == X_SyncCreateAlarm);
        return;
    case X_SyncQueryAlarm:
    case X_SyncDestroyAlarm:
        if (size != 8) break;
        if (!alarm) {
            sync_error(client, X11_SYNC_ERROR + XSyncBadAlarm, id);
            return;
        }
        if (in[1] == X_SyncDestroyAlarm) {
            sync_alarm_destroy(server, alarm);
            return;
        }
        out = packet(client, 1);
        memset(out + 32, 0, 8);
        client->output_size = 40;
        put32(client, out + 4, 2);
        put32(client, out + 8, alarm->counter);
        put32(client, out + 12, XSyncAbsolute);
        sync_put_value(client, out + 16, alarm->threshold);
        put32(client, out + 24, alarm->test_type);
        sync_put_value(client, out + 28, alarm->delta);
        out[36] = alarm->event_clients[client->slot];
        out[37] = alarm->state;
        return;
    case X_SyncCreateFence: {
        if (size != 16) break;
        uint32_t drawable = id, fence_id = get32(client, in + 8);
        if (drawable != X11_ROOT && !find_window(server, drawable) && !find_pixmap(server, drawable)) {
            sync_error(client, BadDrawable, drawable);
            return;
        }
        if (!resource_id_available(client, fence_id)) {
            sync_error(client, BadIDChoice, fence_id);
            return;
        }
        if (in[12] > 1) {
            sync_error(client, BadValue, in[12]);
            return;
        }
        for (size_t i = 0; i < X11_MAX_SYNC_OBJECTS; ++i) {
            if (!server->sync_fences[i].id) {
                server->sync_fences[i] = (struct x11_sync_fence){
                    .owner = client, .id = fence_id, .triggered = in[12],
                };
                return;
            }
        }
        sync_error(client, BadAlloc, fence_id);
        return;
    }
    case X_SyncDestroyFence:
    case X_SyncTriggerFence:
    case X_SyncResetFence:
    case X_SyncQueryFence: {
        if (size != 8) break;
        struct x11_sync_fence *fence = sync_find_fence(server, id);
        if (!fence) {
            sync_error(client, X11_SYNC_ERROR + XSyncBadFence, id);
            return;
        }
        if (in[1] == X_SyncDestroyFence)
            sync_fence_destroy(server, fence);
        else if (in[1] == X_SyncQueryFence)
            packet(client, 1)[8] = fence->triggered;
        else if (in[1] == X_SyncTriggerFence) {
            fence->triggered = true;
            sync_fence_wake(server, id);
        } else if (fence->triggered)
            fence->triggered = false;
        else
            sync_error(client, BadMatch, id);
        return;
    }
    case X_SyncAwaitFence: {
        if (size < 8) break;
        size_t count = (size - 4) / 4;
        bool triggered = false;
        for (size_t i = 0; i < count; ++i) {
            uint32_t fence_id = get32(client, in + 4 + i * 4);
            struct x11_sync_fence *fence = sync_find_fence(server, fence_id);
            if (!fence) {
                sync_error(client, X11_SYNC_ERROR + XSyncBadFence, fence_id);
                return;
            }
            triggered |= fence->triggered;
        }
        if (triggered)
            return;
        uint32_t *wait = malloc(count * sizeof(*wait));
        if (!wait) {
            sync_error(client, BadAlloc, 0);
            return;
        }
        for (size_t i = 0; i < count; ++i)
            wait[i] = get32(client, in + 4 + i * 4);
        client->sync_wait_fences = wait;
        client->sync_wait_count = count;
        return;
    }
    case X_SyncSetPriority:
    case X_SyncGetPriority: {
        if (size != (in[1] == X_SyncSetPriority ? 12 : 8)) break;
        struct x11_client *target = client;
        if (id) {
            target = NULL;
            struct x11_client *candidate;
            wl_list_for_each(candidate, &server->clients, link) {
                if ((id & ~((uint32_t)X11_ID_MASK)) == (candidate->slot + 1) << 20) {
                    target = candidate;
                    break;
                }
            }
        }
        if (!target) {
            sync_error(client, BadValue, id);
            return;
        }
        if (in[1] == X_SyncSetPriority)
            target->sync_priority = (int32_t)get32(client, in + 8);
        else
            put32(client, packet(client, 1) + 8, target->sync_priority);
        return;
    }
    default:
        sync_error(client, BadRequest, 0);
        return;
    }
    sync_error(client, BadLength, 0);
}

#include "dri3.inc"

static void present_request(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    switch (in[1]) {
    case X_PresentQueryVersion: {
        if (size != 12) break;
        uint8_t *out = packet(client, 1);
        put32(client, out + 8, 1);
        if (client->server->render_node[0]) put32(client, out + 12, 2);
        return;
    }
    case X_PresentPixmap:
        if (client->server->render_node[0]) {
            present_pixmap(client, size);
            return;
        }
        request_error(client, X11_PRESENT, BadRequest, 0);
        return;
    case X_PresentQueryCapabilities:
        if (size != 8) break;
        put32(client, packet(client, 1) + 8, client->server->render_node[0] ? PresentCapabilityAsync : 0);
        return;
    case X_PresentSelectInput: {
        if (size != 16) break;
        uint32_t id = get32(client, in + 4), window = get32(client, in + 8);
        uint32_t mask = get32(client, in + 12);
        struct present_subscription *sub = id ? present_find(client, id) : NULL;
        // NVIDIA may unsubscribe after DestroyWindow already removed the event ID.
        if (!mask && !sub && resource_id_available(client, id))
            return;
        if (!find_window(client->server, window) && window != X11_ROOT)
            request_error(client, X11_PRESENT, BadWindow, window);
        else if (mask & ~PresentAllEvents)
            request_error(client, X11_PRESENT, BadValue, mask);
        else if (sub && sub->window != window)
            request_error(client, X11_PRESENT, BadMatch, window);
        else if (!sub && !resource_id_available(client, id))
            request_error(client, X11_PRESENT, BadIDChoice, id);
        else if (!sub && !(sub = present_find(client, 0)))
            request_error(client, X11_PRESENT, BadAlloc, 0);
        else {
            *sub = (struct present_subscription){mask ? id : 0, window, mask};
            return;
        }
        put16(client, client->output + 8, in[1]);
        return;
    }
    default:
        request_error(client, X11_PRESENT, BadRequest, 0);
        put16(client, client->output + 8, in[1]);
        return;
    }
    request_error(client, X11_PRESENT, BadLength, 0);
    put16(client, client->output + 8, in[1]);
}

// Direct GLX clients render locally and transfer pixels through core X11.
// Each buffering mode has a distinct TrueColor visual and FBConfig.
static void glx_error(struct x11_client *client, uint8_t error, uint32_t value)
{
    request_error(client, X11_GLX, error, value);
    put16(client, client->output + 8, client->input[1]);
}

static size_t glx_write_config(struct x11_client *client, bool fb, bool double_buffered)
{
    uint32_t visual_id = double_buffered ? X11_VISUAL : X11_SINGLE_VISUAL;
    uint32_t config_id = double_buffered ? X11_FBCONFIG : X11_SINGLE_FBCONFIG;
    const uint32_t visual[] = {
        visual_id, TrueColor, 1, 8, 8, 8, 0, 0, 0, 0, 0,
        double_buffered, 0, 24, 24, 8, 0, 0
    };
    const uint32_t config[] = {
        GLX_FBCONFIG_ID, config_id, GLX_VISUAL_ID, visual_id,
        GLX_X_VISUAL_TYPE, GLX_TRUE_COLOR, GLX_X_RENDERABLE, 1,
        GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT | GLX_PBUFFER_BIT,
        GLX_MAX_PBUFFER_WIDTH, X11_MAX_PBUFFER_SIDE, GLX_MAX_PBUFFER_HEIGHT, X11_MAX_PBUFFER_SIDE,
        GLX_MAX_PBUFFER_PIXELS, X11_MAX_BACKING_PIXELS,
        GLX_DOUBLEBUFFER, double_buffered, GLX_STEREO, 0, GLX_BUFFER_SIZE, 24,
        GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, GLX_ALPHA_SIZE, 0,
        GLX_DEPTH_SIZE, 24, GLX_STENCIL_SIZE, 8, GLX_AUX_BUFFERS, 0,
        GLX_ACCUM_RED_SIZE, 0, GLX_ACCUM_GREEN_SIZE, 0,
        GLX_ACCUM_BLUE_SIZE, 0, GLX_ACCUM_ALPHA_SIZE, 0,
        GLX_LEVEL, 0, GLX_CONFIG_CAVEAT, GLX_NONE, GLX_TRANSPARENT_TYPE, GLX_NONE
    };
    const uint32_t *data = fb ? config : visual;
    size_t words = (fb ? sizeof(config) : sizeof(visual)) / sizeof(*data);
    for (size_t i = 0; i < words; ++i)
        put32(client, client->output + client->output_size + 4 * i, data[i]);
    client->output_size += words * 4;
    return words;
}

static void glx_request(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = size >= 8 ? get32(client, in + 4) : 0;
    uint8_t *out;
    static const char extensions[] = "GLX_ARB_create_context GLX_ARB_create_context_profile GLX_EXT_libglvnd";
    switch (in[1]) {
    case X_GLXQueryVersion:
        if (size != 12) break;
        out = packet(client, 1);
        put32(client, out + 8, 1);
        put32(client, out + 12, 4);
        return;
    case X_GLXQueryServerString:
    case X_GLXQueryExtensionsString: {
        if (size != (in[1] == X_GLXQueryServerString ? 12 : 8)) break;
        if (id) {
            glx_error(client, BadValue, id);
            return;
        }
        uint32_t key = size == 12 ? get32(client, in + 8) : GLX_EXTENSIONS;
        /* GLVND chooses the first available driver in the client namespace.
         * Sandboxed clients may lack the host GPU's vendor library. */
        const char *vendor = getenv("__GLX_VENDOR_LIBRARY_NAME");
        const char *str = key == 0x20F6 /* GLX_VENDOR_NAMES_EXT */ ?
                          (vendor && !strcmp(vendor, "nvidia") ? "nvidia mesa" : "mesa") :
                          key == GLX_VENDOR ? "X12" : key == GLX_VERSION ? "1.4" :
                          key == GLX_EXTENSIONS ? extensions : "";
        size_t n = strlen(str) + 1;
        out = packet(client, 1);
        put32(client, out + 4, padded(n) / 4);
        put32(client, out + 12, n);
        memset(out + 32, 0, padded(n));
        memcpy(out + 32, str, n);
        client->output_size += padded(n);
        return;
    }
    case X_GLXGetVisualConfigs:
    case X_GLXGetFBConfigs: {
        if (size != 8) break;
        if (id) {
            glx_error(client, BadValue, id);
            return;
        }
        bool fb = in[1] == X_GLXGetFBConfigs;
        out = packet(client, 1);
        size_t words = glx_write_config(client, fb, true);
        glx_write_config(client, fb, false);
        put32(client, out + 4, 2 * words);
        put32(client, out + 8, 2);
        put32(client, out + 12, fb ? words / 2 : words);
        return;
    }
    case X_GLXClientInfo:
        if (size < 16 || padded(get32(client, in + 12)) != size - 16) break;
        return;
    case X_GLXSetClientInfoARB:
    case X_GLXSetClientInfo2ARB:
        if (size < 24) break;
        if ((uint64_t)get32(client, in + 12) * (in[1] == X_GLXSetClientInfoARB ? 8 : 12) +
            padded(get32(client, in + 16)) + padded(get32(client, in + 20)) != size - 24)
            break;
        return;
    case X_GLXCreateContext:
    case X_GLXCreateNewContext:
    case X_GLXCreateContextAttribsARB:
    case X_GLXCreateWindow: {
        bool legacy = in[1] == X_GLXCreateContext;
        bool window = in[1] == X_GLXCreateWindow;
        size_t base = legacy || window ? 24 : 28;
        if (size < base) break;
        size_t pairs = window || in[1] == X_GLXCreateContextAttribsARB ?
                       get32(client, in + base - 4) : 0;
        if (pairs != (size - base) / 8 || (size - base) % 8) break;
        uint32_t screen = get32(client, in + (window ? 4 : 12));
        uint32_t format = get32(client, in + 8);
        if (screen) {
            glx_error(client, BadValue, screen);
            return;
        }
        if (format != (legacy ? X11_VISUAL : X11_FBCONFIG) &&
            format != (legacy ? X11_SINGLE_VISUAL : X11_SINGLE_FBCONFIG)) {
            glx_error(client, legacy ? BadValue : X11_GLX_ERROR + GLXBadFBConfig, format);
            return;
        }
        if (window) {
            uint32_t xid = get32(client, in + 12);
            if (!find_window(client->server, xid)) {
                glx_error(client, BadWindow, xid);
                return;
            }
            id = get32(client, in + 16);
        } else if (!in[in[1] == X_GLXCreateNewContext ? 24 : 20]) {
            glx_error(client, BadMatch, id);
            return;
        }
        if (!resource_id_available(client, id)) {
            glx_error(client, BadIDChoice, id);
            return;
        }
        struct glx_resource *slot = glx_find(client, 0);
        if (!slot) {
            glx_error(client, BadAlloc, 0);
            return;
        }
        *slot = (struct glx_resource){.id = id, .window = window ? get32(client, in + 12) : 0,
                                      .config = format};
        return;
    }
    case X_GLXCreatePbuffer: {
        /* Software GLX drivers also address the pbuffer as an X drawable. */
        if (size < 20 || (size - 20) % 8 || get32(client, in + 16) != (size - 20) / 8)
            break;
        uint32_t config_id = get32(client, in + 8);
        if (id) {
            glx_error(client, BadValue, id);
            return;
        }
        if (config_id != X11_FBCONFIG && config_id != X11_SINGLE_FBCONFIG) {
            glx_error(client, X11_GLX_ERROR + GLXBadFBConfig, config_id);
            return;
        }
        uint32_t width = 0, height = 0;
        struct glx_resource pb = {.id = get32(client, in + 12), .config = config_id};
        if (!resource_id_available(client, pb.id)) {
            glx_error(client, BadIDChoice, pb.id);
            return;
        }
        for (size_t i = 20; i < size; i += 8) {
            uint32_t attr = get32(client, in + i), value = get32(client, in + i + 4);
            switch (attr) {
            case GLX_USE_GL:
                if (value == 1) break;
                glx_error(client, BadValue, value);
                return;
            case GLX_PBUFFER_WIDTH: width = value; break;
            case GLX_PBUFFER_HEIGHT: height = value; break;
            case GLX_PRESERVED_CONTENTS: pb.preserved = value; break;
            case GLX_LARGEST_PBUFFER: pb.largest = value; break;
            default:
                glx_error(client, BadValue, attr);
                return;
            }
        }
        if (!width || !height) {
            glx_error(client, BadValue, 0);
            return;
        }
        struct glx_resource *slot = glx_find(client, 0);
        if (pb.largest) {
            if (width > X11_MAX_PBUFFER_SIDE) width = X11_MAX_PBUFFER_SIDE;
            if (height > X11_MAX_PBUFFER_SIDE) height = X11_MAX_PBUFFER_SIDE;
            size_t available = X11_MAX_BACKING_PIXELS - client->server->backing_pixels;
            if (width > available) width = available;
            if (width && height > available / width) height = available / width;
        }
        if (!slot || !width || width > X11_MAX_PBUFFER_SIDE || height > X11_MAX_PBUFFER_SIDE ||
            !(pb.pbuffer = allocate_pixmap(client, pb.id, width, height, 24, -1))) {
            glx_error(client, BadAlloc, pb.id);
            return;
        }
        *slot = pb;
        return;
    }
    case X_GLXGetDrawableAttributes: {
        if (size != 8) break;
        struct glx_resource *slot = id ? glx_find(client, id) : NULL;
        bool pbuffer = slot && slot->pbuffer;
        struct x11_window *win = pbuffer ? NULL : find_window(client->server, slot ? slot->window : id);
        if (!win && !pbuffer) {
            glx_error(client, X11_GLX_ERROR + GLXBadDrawable, id);
            return;
        }
        uint32_t visual_id = win && win->visual ? win->visual : X11_VISUAL;
        uint32_t config_id = slot ? slot->config :
            visual_id == X11_SINGLE_VISUAL ? X11_SINGLE_FBCONFIG : X11_FBCONFIG;
        uint32_t attrs[] = {GLX_WIDTH, pbuffer ? slot->pbuffer->width : win->width,
                            GLX_HEIGHT, pbuffer ? slot->pbuffer->height : win->height,
                            GLX_FBCONFIG_ID, config_id, GLX_VISUAL_ID, pbuffer ? 0 : visual_id,
                            GLX_DRAWABLE_TYPE, pbuffer ? GLX_PBUFFER_BIT : GLX_WINDOW_BIT,
                            GLX_PRESERVED_CONTENTS, pbuffer && slot->preserved,
                            GLX_LARGEST_PBUFFER, pbuffer && slot->largest};
        out = packet(client, 1);
        put32(client, out + 4, sizeof(attrs) / 4);
        put32(client, out + 8, sizeof(attrs) / 8);
        for (size_t i = 0; i < sizeof(attrs) / 4; i++)
            put32(client, out + 32 + 4 * i, attrs[i]);
        client->output_size += sizeof(attrs);
        return;
    }
    case X_GLXMakeCurrent:
    case X_GLXMakeContextCurrent: {
        bool separate = in[1] == X_GLXMakeContextCurrent;
        if (size != (separate ? 20 : 16)) break;
        uint32_t context = get32(client, in + (separate ? 16 : 8));
        struct glx_resource *slot = glx_find(client, context);
        if (context && (!slot || slot->window || slot->pbuffer)) {
            glx_error(client, X11_GLX_ERROR + GLXBadContext, context);
            return;
        }
        for (int i = 0; i < (separate ? 2 : 1); i++) {
            uint32_t drawable = get32(client, in + (separate ? 8 + i * 4 : 4));
            if (!!drawable != !!context) {
                glx_error(client, BadMatch, drawable);
                return;
            }
            slot = glx_find(client, drawable);
            if (drawable && !(slot && (slot->window || slot->pbuffer)) && !find_window(client->server, drawable)) {
                glx_error(client, X11_GLX_ERROR + GLXBadDrawable, drawable);
                return;
            }
        }
        put32(client, packet(client, 1) + 8, context);
        return;
    }
    case X_GLXDestroyPbuffer:
    case X_GLXDestroyWindow:
    case X_GLXDestroyContext:
    case X_GLXIsDirect: {
        if (size != 8) break;
        bool window = in[1] == X_GLXDestroyWindow;
        struct glx_resource *slot = glx_find(client, id);
        bool pbuffer = in[1] == X_GLXDestroyPbuffer;
        if (!id || !slot || !!slot->window != window || !!slot->pbuffer != pbuffer) {
            glx_error(client, X11_GLX_ERROR + (window ? GLXBadWindow :
                pbuffer ? GLXBadPbuffer : GLXBadContext), id);
            return;
        }
        if (in[1] == X_GLXIsDirect)
            packet(client, 1)[8] = 1;
        else {
            if (slot->pbuffer)
                pixmap_release_id(slot->pbuffer);
            *slot = (struct glx_resource){0};
        }
        return;
    }
    default:
        glx_error(client, BadRequest, 0);
        return;
    }
    glx_error(client, BadLength, 0);
}

/* MIT-SHM 1.1. Attachments belong to the requesting local connection.
 * Image transfers share the ordinary PutImage/GetImage raster paths. */
static void shm_request(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint8_t minor = in[1];
    static const unsigned sizes[] = {4, 16, 8, 40, 32};
    if (minor >= sizeof(sizes) / sizeof(sizes[0])) {
        request_error(client, X11_SHM, BadRequest, 0);
        return;
    }
    if (size != sizes[minor]) {
        request_error(client, X11_SHM, BadLength, 0);
        return;
    }
    if (minor == X_ShmQueryVersion) {
        uint8_t *out = packet(client, 1);
        put16(client, out + 8, 1);
        put16(client, out + 10, 1);
        put16(client, out + 12, geteuid());
        put16(client, out + 14, getegid());
        out[16] = ZPixmap;
        return;
    }
    unsigned pos = minor == X_ShmPutImage ? 32 : minor == X_ShmGetImage ? 24 : 4;
    uint32_t id = get32(client, in + pos);
    if (minor == X_ShmAttach) {
        if (!resource_id_available(client, id)) {
            request_error(client, X11_SHM, BadIDChoice, id);
            return;
        }
        struct x11_segment *slot = find_segment(client, 0);
        if (!slot || in[12] > 1) {
            request_error(client, X11_SHM, slot ? BadValue : BadAlloc, in[12]);
            return;
        }
        int shmid = get32(client, in + 8);
        struct shmid_ds info;
        void *data = shmat(shmid, NULL, in[12] ? SHM_RDONLY : 0);
        if (data == (void *)-1 || shmctl(shmid, IPC_STAT, &info) ||
            info.shm_perm.uid != geteuid()) {
            if (data != (void *)-1) shmdt(data);
            request_error(client, X11_SHM, BadAccess, id);
            return;
        }
        *slot = (struct x11_segment){id, data, info.shm_segsz, in[12]};
        return;
    }
    struct x11_segment *segment = id ? find_segment(client, id) : NULL;
    if (!segment) {
        request_error(client, X11_SHM, X11_SHM_ERROR, id);
        return;
    }
    if (minor == X_ShmDetach) {
        shmdt(segment->data);
        *segment = (struct x11_segment){0};
    } else if (minor == X_ShmPutImage)
        put_image(client, size, segment);
    else
        get_image(client, segment);
}

/* Resolve XIDs using the local socket credentials, independently of any
 * _NET_WM_PID property supplied by the window owner. */
static void xres_request(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint8_t *out;
    switch (in[1]) {
    case X_XResQueryVersion:
        if (size != 8) break;
        out = packet(client, 1);
        put16(client, out + 8, 1);
        put16(client, out + 10, 2);
        return;
    case X_XResQueryClients:
    case X_XResQueryClientIds: {
        bool ids = in[1] == X_XResQueryClientIds;
        if (ids ? size < 8 || (size - 8) % 8 || get32(client, in + 4) != (size - 8) / 8 :
                  size != 4)
            break;
        uint32_t masks[X11_MAX_CLIENTS] = {0}, all = 0;
        for (size_t pos = 8; pos < size; pos += 8) {
            uint32_t xid = get32(client, in + pos), mask = get32(client, in + pos + 4);
            unsigned base = xid >> 20;
            if (!mask) mask = X_XResClientXIDMask | X_XResLocalClientPIDMask;
            if (!xid)
                all |= mask;
            else if (base && base <= X11_MAX_CLIENTS)
                masks[base - 1] |= mask;
        }
        out = packet(client, 1);
        uint32_t count = 0;
        struct x11_client *peer;
        wl_list_for_each(peer, &client->server->clients, link) {
            if (!peer->established) continue;
            uint32_t base = (peer->slot + 1) << 20;
            uint8_t *item = out + client->output_size;
            if (!ids) {
                put32(client, item, base);
                put32(client, item + 4, X11_ID_MASK);
                client->output_size += 8;
                ++count;
                continue;
            }
            uint32_t mask = all | masks[peer->slot];
            if (mask & X_XResClientXIDMask) {
                put32(client, item, base);
                put32(client, item + 4, X_XResClientXIDMask);
                put32(client, item + 8, 0);
                item += 12;
                client->output_size += 12;
                ++count;
            }
            if (mask & X_XResLocalClientPIDMask) {
                put32(client, item, base);
                put32(client, item + 4, X_XResLocalClientPIDMask);
                put32(client, item + 8, 4);
                put32(client, item + 12, peer->pid);
                client->output_size += 16;
                ++count;
            }
        }
        put32(client, out + 4, (client->output_size - 32) / 4);
        put32(client, out + 8, count);
        return;
    }
    default:
        request_error(client, X11_XRES, BadRequest, 0);
        return;
    }
    request_error(client, X11_XRES, BadLength, 0);
}

/* Export the same two groups and shift levels as GetKeyboardMapping. */
static void xkb_map_reply(struct x11_client *client, struct xkb_keymap *keymap, bool complete)
{
    const uint8_t *in = client->input;
    unsigned full = complete ? XkbAllMapComponentsMask : get16(client, in + 6);
    unsigned partial = complete ? 0 : get16(client, in + 8);
    unsigned present = (full | partial) & XkbAllClientInfoMask;
    present |= full & XkbAllServerInfoMask;
    if (client->server->debug)
        fprintf(stderr, "x12: XKB map full=%#x partial=%#x\n", full, partial);
    unsigned first = full & XkbKeySymsMask ? X11_MIN_KEYCODE : in[12];
    unsigned count = full & XkbKeySymsMask ? X11_KEYCODE_COUNT : in[13];
    unsigned start = full & XkbKeyTypesMask ? 0 : in[10];
    unsigned types = full & XkbKeyTypesMask ? 4 : in[11];
    unsigned mod_first = full & XkbModifierMapMask ? X11_MIN_KEYCODE : in[22];
    unsigned mod_count = full & XkbModifierMapMask ? X11_KEYCODE_COUNT : in[23];
    if (((present & XkbKeyTypesMask) && start + types > 4) ||
        ((present & XkbKeySymsMask) && first + count > 256) ||
        ((present & XkbModifierMapMask) && mod_first + mod_count > 256)) {
        request_error(client, X11_XKB, BadValue, 0);
        return;
    }
    uint8_t *out = packet(client, 1);
    memset(out + 32, 0, 8);
    out[1] = 3;
    out[10] = X11_MIN_KEYCODE;
    out[11] = X11_MAX_KEYCODE;
    put16(client, out + 12, present);
    out[16] = 4;
    uint8_t *p = out + 40;
    if (present & XkbKeyTypesMask) {
        out[14] = start;
        out[15] = types;
        for (unsigned i = start; i < start + types; ++i) {
            /* ONE_LEVEL, TWO_LEVEL, ALPHABETIC and KEYPAD. */
            unsigned extra = i == 2 ? LockMask : i == 3 ? Mod2Mask : 0;
            unsigned entries = extra ? 2 : i ? 1 : 0;
            memset(p, 0, 8 + entries * 8);
            p[0] = p[1] = i ? ShiftMask | extra : 0;
            p[4] = i ? 2 : 1;
            p[5] = entries;
            p += 8;
            for (unsigned j = 0; j < entries; ++j) {
                p[0] = 1;
                p[1] = p[3] = j ? extra : ShiftMask;
                p[2] = 1;
                p += 8;
            }
        }
    }
    if (present & XkbKeySymsMask) {
        out[17] = first;
        out[20] = count;
        unsigned total = 0;
        for (unsigned key = first; key < first + count; ++key) {
            uint32_t sym[X11_KEYSYMS_PER_KEY];
            x11_keysyms(keymap, key, sym);
            unsigned groups = sym[2] || sym[3] ? 2 : sym[0] || sym[1] ? 1 : 0;
            unsigned width = sym[1] || sym[3] ? 2 : groups ? 1 : 0;
            memset(p, 0, 8);
            for (unsigned g = 0; g < groups; ++g) {
                uint32_t base = sym[2*g], shifted = sym[2*g+1];
                if (!shifted)
                    continue;
                p[g] = base != shifted && xkb_keysym_to_upper(base) == shifted ? 2 :
                    shifted >= XKB_KEY_KP_0 && shifted <= XKB_KEY_KP_9 ? 3 : 1;
            }
            p[4] = groups;
            p[5] = width;
            put16(client, p + 6, groups * width);
            p += 8;
            for (unsigned g = 0; g < groups; ++g) {
                for (unsigned level = 0; level < width; ++level) {
                    put32(client, p, sym[2*g + level]);
                    p += 4;
                    ++total;
                }
            }
        }
        put16(client, out + 18, total);
    }
    uint8_t mods[256] = {0};
    if (present & (XkbModifierMapMask | XkbKeyActionsMask)) {
        struct x11_modifier_map map;
        if (x11_modifier_map(keymap, &map) < 0) {
            request_error(client, X11_XKB, BadAlloc, 0);
            return;
        }
        for (unsigned i = 0; i < X11_MODIFIER_COUNT; ++i)
            for (unsigned j = 0; j < map.counts[i]; ++j)
                mods[map.keys[i][j]] |= 1u << i;
    }
    if (present & XkbKeyActionsMask) {
        out[21] = X11_MIN_KEYCODE;
        out[24] = X11_KEYCODE_COUNT;
        uint8_t *counts = p;
        p += padded(X11_KEYCODE_COUNT);
        memset(counts, 0, padded(X11_KEYCODE_COUNT));
        unsigned total = 0;
        for (unsigned key = X11_MIN_KEYCODE; key <= X11_MAX_KEYCODE; ++key) {
            if (!mods[key])
                continue;
            uint32_t sym[X11_KEYSYMS_PER_KEY];
            x11_keysyms(keymap, key, sym);
            unsigned groups = sym[2] || sym[3] ? 2 : sym[0] || sym[1] ? 1 : 0;
            unsigned n = groups * (sym[1] || sym[3] ? 2 : 1);
            counts[key - X11_MIN_KEYCODE] = n;
            for (unsigned i = 0; i < n; ++i) {
                memset(p, 0, 8);
                p[0] = sym[0] == XKB_KEY_Caps_Lock || sym[0] == XKB_KEY_Num_Lock ?
                    XkbSA_LockMods : XkbSA_SetMods;
                p[1] = XkbSA_UseModMapMods;
                p[2] = p[3] = mods[key];
                p += 8;
                ++total;
            }
        }
        put16(client, out + 22, total);
    }
    if (present & XkbKeyBehaviorsMask) {
        out[25] = X11_MIN_KEYCODE;
        out[26] = X11_KEYCODE_COUNT;
    }
    if (present & XkbExplicitComponentsMask) {
        out[28] = X11_MIN_KEYCODE;
        out[29] = X11_KEYCODE_COUNT;
    }
    if (present & XkbVirtualModMapMask) {
        out[34] = X11_MIN_KEYCODE;
        out[35] = X11_KEYCODE_COUNT;
    }
    if (present & XkbModifierMapMask) {
        out[31] = mod_first;
        out[32] = mod_count;
        for (unsigned k = mod_first; k < mod_first + mod_count; ++k) {
            if (mods[k]) {
                *p++ = k;
                *p++ = mods[k];
                out[33]++;
            }
        }
        if (out[33] & 1) {
            put16(client, p, 0);
            p += 2;
        }
    }
    client->output_size = p - out;
    put32(client, out + 4, (client->output_size - 32) / 4);
}

struct xkb_keymap *x12_x11_keymap(struct x12_x11 *server)
{
    return server && server->configured_keymap ? server->default_keymap : NULL;
}

static void xkb_mapping_changed(struct x12_x11 *server)
{
    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link) {
        if (!client->established) continue;
        if (client->xkb_new_events & XkbNKN_KeycodesMask) {
            uint8_t *out = queue_event(client, X11_XKB_EVENT);
            if (!out) continue;
            out[1] = XkbNewKeyboardNotify;
            put32(client, out + 4, monotonic_ms());
            out[8] = out[9] = 3;
            out[10] = out[12] = X11_MIN_KEYCODE;
            out[11] = out[13] = X11_MAX_KEYCODE;
            out[14] = X11_XKB;
            out[15] = X_kbGetKbdByName;
            put16(client, out + 16, XkbNKN_KeycodesMask);
        } else if (client->xkb_map_events) {
            uint8_t *out = queue_event(client, X11_XKB_EVENT);
            if (!out) continue;
            out[1] = XkbMapNotify;
            put32(client, out + 4, monotonic_ms());
            out[8] = 3;
            put16(client, out + 10, XkbAllMapComponentsMask);
            out[12] = X11_MIN_KEYCODE;
            out[13] = X11_MAX_KEYCODE;
            out[15] = 4;
            for (int i = 16; i <= 26; i += 2) {
                out[i] = X11_MIN_KEYCODE;
                out[i + 1] = X11_KEYCODE_COUNT;
            }
        } else {
            uint8_t *out = queue_event(client, MappingNotify);
            if (!out) continue;
            out[4] = MappingKeyboard;
            out[5] = X11_MIN_KEYCODE;
            out[6] = X11_KEYCODE_COUNT;
        }
    }
}

static void xkb_by_name(struct x11_client *client, size_t size)
{
    struct x12_x11 *server = client->server;
    const uint8_t *in = client->input;
    bool load = in[10];
    uint16_t need = get16(client, in + 6), want = get16(client, in + 8);
    struct xkb_keymap *map = x11_compile_components(in + 12, size - 12);
    uint16_t found = map ? (need | want) & ~XkbGBN_GeometryMask & XkbGBN_AllComponentsMask : 0;
    bool ready = map && !(need & ~found) &&
        (!load || x12_input_set_keymap(server->compositor, map));
    uint8_t *out = packet(client, 1);
    out[1] = 3;
    out[8] = X11_MIN_KEYCODE;
    out[9] = X11_MAX_KEYCODE;
    put16(client, out + 12, found);
    if (!ready) {
        xkb_keymap_unref(map);
        return;
    }
    out[10] = out[11] = load;
    if (found & (XkbGBN_TypesMask | XkbGBN_SymbolsMask)) {
        uint8_t header[32];
        memcpy(header, out, 32);
        xkb_map_reply(client, map, true);
        size_t bytes = client->output_size;
        memmove(out + 32, out, bytes);
        memcpy(out, header, 32);
        put32(client, out + 4, bytes / 4);
        put16(client, out + 14, found & (XkbGBN_TypesMask | XkbGBN_SymbolsMask));
        client->output_size = 32 + bytes;
    }
    if (load) {
        xkb_keymap_unref(server->default_keymap);
        server->default_keymap = map;
        server->configured_keymap = true;
        xkb_mapping_changed(server);
    } else {
        xkb_keymap_unref(map);
    }
}

static void xkb_request(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    struct wlr_keyboard *kbd = client->server->compositor->seat->keyboard_state.keyboard;
    struct xkb_keymap *map = kbd && kbd->keymap ? kbd->keymap : client->server->default_keymap;
    if (client->server->debug)
        fprintf(stderr, "x12: XKB minor=%u size=%zu\n", in[1], size);
    uint8_t *out;
    switch (in[1]) {
    case X_kbUseExtension:
        if (size != 8) break;
        out = packet(client, 1);
        out[1] = get16(client, in + 4) == XkbMajorVersion;
        put16(client, out + 8, XkbMajorVersion);
        put16(client, out + 10, XkbMinorVersion);
        return;
    case X_kbSelectEvents: {
        if (size < 16) break;
        uint16_t affect = get16(client, in + 6);
        uint16_t clear = get16(client, in + 8), all = get16(client, in + 10);
        if (affect & XkbNewKeyboardNotifyMask) {
            if (clear & XkbNewKeyboardNotifyMask)
                client->xkb_new_events = 0;
            else if (all & XkbNewKeyboardNotifyMask)
                client->xkb_new_events = XkbAllNewKeyboardEventsMask;
            else {
                if (size < 20) break;
                uint16_t change = get16(client, in + 16);
                client->xkb_new_events = (client->xkb_new_events & ~change) |
                    (get16(client, in + 18) & change);
            }
        }
        if (affect & XkbMapNotifyMask) {
            uint16_t change = get16(client, in + 12);
            client->xkb_map_events = (client->xkb_map_events & ~change) |
                (get16(client, in + 14) & change);
        }
        if (!(affect & XkbStateNotifyMask))
            return;
        if (clear & XkbStateNotifyMask)
            client->xkb_state_events = 0;
        else if (all & XkbStateNotifyMask)
            client->xkb_state_events = XkbAllStateComponentsMask;
        else {
            /* MapNotify has fixed fields. Only NewKeyboardNotify can
             * precede the variable StateNotify detail pair. */
            size_t pos = 16;
            if (affect & ~(clear | all) & XkbNewKeyboardNotifyMask)
                pos += 4;
            if (size < pos + 4) break;
            uint16_t change = get16(client, in + pos);
            client->xkb_state_events = (client->xkb_state_events & ~change) |
                (get16(client, in + pos + 2) & change);
        }
        return;
    }
    case X_kbGetKbdByName:
        if (size < 20) break;
        xkb_by_name(client, size);
        return;
    case X_kbGetMap:
        if (size != 28) break;
        xkb_map_reply(client, map, false);
        return;
    case X_kbGetState:
        if (size != 8) break;
        out = packet(client, 1);
        out[1] = 3;
        if (kbd) {
            out[9] = core_modifiers(client->server, kbd->modifiers.depressed);
            out[10] = core_modifiers(client->server, kbd->modifiers.latched);
            out[11] = core_modifiers(client->server, kbd->modifiers.locked);
            out[12] = out[13] = kbd->modifiers.group;
            out[8] = out[9] | out[10] | out[11];
            memset(out + 18, out[8], 5);
        }
        return;
    case X_kbGetControls:
        if (size != 8) break;
        out = packet(client, 1);
        memset(out + 32, 0, 60);
        client->output_size = 92;
        put32(client, out + 4, 15);
        out[1] = 3;
        out[8] = 1;
        out[9] = xkb_keymap_num_layouts(map) > 1 ? 2 : 1;
        put16(client, out + 20, 600);
        put16(client, out + 22, 40);
        put32(client, out + 56, XkbRepeatKeysMask);
        for (unsigned k = X11_MIN_KEYCODE; k <= X11_MAX_KEYCODE; ++k)
            if (xkb_keymap_key_repeats(map, k))
                out[60 + k / 8] |= 1u << (k % 8);
        return;
    case X_kbGetNames: {
        if (size != 12) break;
        uint32_t which = get32(client, in + 8) & (XkbKeyNamesMask | XkbKeyTypeNamesMask |
            XkbKTLevelNamesMask | XkbIndicatorNamesMask | XkbVirtualModNamesMask |
            XkbGroupNamesMask | XkbKeyAliasesMask | XkbComponentNamesMask);
        out = packet(client, 1);
        out[1] = 3;
        put32(client, out + 8, which);
        out[12] = X11_MIN_KEYCODE;
        out[13] = X11_MAX_KEYCODE;
        out[14] = 4;
        for (unsigned component = 0; component < 6; ++component) {
            if (!(which & (1u << component)))
                continue;
            uint32_t atom = 0;
            if (component != 1)
                x11_atom_intern(&client->server->atoms, "X12", 3, false, &atom);
            put32(client, out + client->output_size, atom);
            client->output_size += 4;
        }
        if (which & XkbKeyTypeNamesMask) {
            const char *names[] = {"ONE_LEVEL", "TWO_LEVEL", "ALPHABETIC", "KEYPAD"};
            for (unsigned i = 0; i < 4; ++i) {
                uint32_t atom = 0;
                x11_atom_intern(&client->server->atoms, names[i], strlen(names[i]), false, &atom);
                put32(client, out + client->output_size, atom);
                client->output_size += 4;
            }
        }
        if (which & XkbKTLevelNamesMask) {
            const uint8_t levels[] = {1, 2, 2, 2};
            memcpy(out + client->output_size, levels, 4);
            client->output_size += 4;
            put16(client, out + 26, 7);
            memset(out + client->output_size, 0, 28);
            client->output_size += 28;
        }
        if (which & XkbGroupNamesMask) {
            for (unsigned i = 0; i < 2 && i < xkb_keymap_num_layouts(map); ++i) {
                const char *name = xkb_keymap_layout_get_name(map, i);
                uint32_t atom = 0;
                if (name)
                    x11_atom_intern(&client->server->atoms, name, strlen(name), false, &atom);
                out[15] |= 1u << i;
                put32(client, out + client->output_size, atom);
                client->output_size += 4;
            }
        }
        if (which & XkbKeyNamesMask) {
            out[18] = X11_MIN_KEYCODE;
            out[19] = X11_KEYCODE_COUNT;
            for (unsigned k = X11_MIN_KEYCODE; k <= X11_MAX_KEYCODE; ++k) {
                const char *name = xkb_keymap_key_get_name(map, k);
                memset(out + client->output_size, 0, 4);
                if (name)
                    memcpy(out + client->output_size, name, strnlen(name, 4));
                client->output_size += 4;
            }
        }
        put32(client, out + 4, (client->output_size - 32) / 4);
        return;
    }
    case X_kbGetDeviceInfo:
        if (size != 16) break;
        out = packet(client, 1);
        out[1] = 3;
        out[21] = 1;
        put16(client, out + 12, get16(client, in + 6));
        put32(client, out + 4, 4);
        memset(out + 32, 0, 16);
        put16(client, out + 32, 12);
        memcpy(out + 34, "X12 keyboard", 12);
        client->output_size = 48;
        return;
    case X_kbPerClientFlags: {
        if (size != 28) break;
        const uint32_t supported = XkbPCF_DetectableAutoRepeatMask |
            XkbPCF_GrabsUseXKBStateMask | XkbPCF_LookupStateWhenGrabbed;
        uint32_t change = get32(client, in + 8) & supported;
        client->xkb_flags = (client->xkb_flags & ~change) | (get32(client, in + 12) & change);
        out = packet(client, 1);
        out[1] = 3;
        put32(client, out + 8, supported);
        put32(client, out + 12, client->xkb_flags);
        return;
    }
    case X_kbGetCompatMap:
    case X_kbGetIndicatorState:
    case X_kbGetIndicatorMap:
        if (size != (in[1] == X_kbGetIndicatorState ? 8u : 12u))
            break;
        packet(client, 1)[1] = 3;
        return;
    case X_kbBell:
        if (size != 28) break;
        return;
    default:
        request_error(client, X11_XKB, BadRequest, 0);
        put16(client, client->output + 8, in[1]);
        return;
    }
    request_error(client, X11_XKB, BadLength, 0);
    put16(client, client->output + 8, in[1]);
}

/* One master pair and a pair of source devices for the X12 seat. */
static void xi_devices(struct x11_client *client, unsigned requested)
{
    static const char *names[] = {NULL, NULL, "X12 master pointer", "X12 master keyboard",
                                  "X12 pointer", "X12 keyboard"};
    uint8_t *out = packet(client, 1);
    out[1] = X_XIQueryDevice;
    uint8_t *p = out + 32;
    unsigned count = 0;
    for (unsigned id = 2; id <= 5; ++id) {
        if ((requested == XIAllMasterDevices && id > 3) || (requested >= 2 && requested != id))
            continue;
        bool keyboard = id & 1;
        unsigned source = keyboard ? 5 : 4;
        size_t len = strlen(names[id]);
        memset(p, 0, 12 + padded(len));
        put16(client, p, id);
        put16(client, p + 2, id - 1);
        put16(client, p + 4, id < 4 ? (id ^ 1) : id - 2);
        put16(client, p + 6, keyboard ? 1 : 3);
        put16(client, p + 8, len);
        p[10] = 1;
        memcpy(p + 12, names[id], len);
        p += 12 + padded(len);
        ++count;
        if (keyboard) {
            put16(client, p, XIKeyClass);
            put16(client, p + 2, 2 + X11_KEYCODE_COUNT);
            put16(client, p + 4, source);
            put16(client, p + 6, X11_KEYCODE_COUNT);
            for (unsigned k = 0; k < X11_KEYCODE_COUNT; ++k)
                put32(client, p + 8 + 4 * k, X11_MIN_KEYCODE + k);
            p += 8 + 4 * X11_KEYCODE_COUNT;
            continue;
        }
        memset(p, 0, 48);
        put16(client, p, XIButtonClass);
        put16(client, p + 2, 12);
        put16(client, p + 4, source);
        put16(client, p + 6, 9);
        static const char *const labels[] = {
            "Button Left", "Button Middle", "Button Right", "Button Wheel Up",
            "Button Wheel Down", "Button Horiz Wheel Left", "Button Horiz Wheel Right",
            "Button Side", "Button Extra",
        };
        for (unsigned i = 0; i < 9; ++i) {
            uint32_t atom = 0;
            x11_atom_intern(&client->server->atoms, labels[i], strlen(labels[i]), false, &atom);
            put32(client, p + 12 + i * 4, atom);
        }
        p += 48;
        for (unsigned axis = 0; axis < 2; ++axis) {
            uint32_t label = 0;
            x11_atom_intern(&client->server->atoms, axis ? "Rel Y" : "Rel X", 5, false, &label);
            memset(p, 0, 44);
            put16(client, p, XIValuatorClass);
            put16(client, p + 2, 11);
            put16(client, p + 4, source);
            put16(client, p + 6, axis);
            put32(client, p + 8, label);
            put32(client, p + 12, UINT32_MAX);
            put32(client, p + 20, UINT32_MAX);
            p[40] = XIModeRelative;
            p += 44;
        }
    }
    put16(client, out + 8, count);
    put32(client, out + 4, (p - out - 32) / 4);
    client->output_size = p - out;
}

/* Event masks are byte arrays regardless of the connection byte order. */
static uint32_t xi_read_mask(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void xinput_request(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint8_t error = BadLength;
    switch (in[1]) {
    case X_GetExtensionVersion:
    case X_XIQueryVersion: {
        if (size < 8 || size != (in[1] == X_XIQueryVersion ? 8 : 8 + padded(get16(client, in + 4))))
            break;
        uint8_t *out = packet(client, 1);
        out[1] = in[1];
        put16(client, out + 8, 2);
        out[12] = in[1] == X_GetExtensionVersion;
        return;
    }
    case X_XIPassiveGrabDevice:
    case X_XIPassiveUngrabDevice: {
        bool remove = in[1] == X_XIPassiveUngrabDevice;
        size_t header = remove ? 20 : 32;
        if (size < header) break;
        unsigned count = get16(client, in + (remove ? 14 : 22));
        size_t mask_bytes = remove ? 0 : 4u * get16(client, in + 24);
        if (size != header + mask_bytes + count * 4u) break;
        uint32_t id = get32(client, in + (remove ? 4 : 8));
        uint32_t detail = get32(client, in + (remove ? 8 : 16));
        unsigned device = get16(client, in + (remove ? 12 : 20));
        unsigned kind = in[remove ? 16 : 26];
        bool key = kind == XIGrabtypeKeycode;
        struct x11_window *window = id == X11_ROOT ? client->server->root_grab_window :
            find_window(client->server, id);
        if (!window) { error = BadWindow; break; }
        if (kind > XIGrabtypeKeycode || detail > 255 ||
            (key && detail && detail < X11_MIN_KEYCODE)) { error = BadValue; break; }
        if (device != (key ? 3 : 2) && device != XIAllMasterDevices && device != XIAllDevices) {
            error = 162;
            break;
        }
        if (!remove && (in[27] != XIGrabModeAsync || in[28] != XIGrabModeAsync ||
                        in[29] > 1 || get32(client, in + 12))) {
            error = BadImplementation;
            break;
        }
        if (!remove && count > (client->output_capacity - 32) / 8) { error = BadAlloc; break; }
        const uint8_t *mods = in + header + mask_bytes;
        for (unsigned i = 0; i < count; ++i) {
            uint32_t mod = get32(client, mods + i * 4);
            if (mod > 255 && mod != XIAnyModifier) { error = BadValue; goto invalid; }
        }
        uint32_t events = mask_bytes ? xi_read_mask(in + header) : 0;
        uint8_t *out = remove ? NULL : packet(client, 1);
        unsigned failed = 0;
        for (unsigned i = 0; i < count; ++i) {
            uint32_t mod = get32(client, mods + i * 4);
            uint16_t core = mod == XIAnyModifier ? AnyModifier : mod;
            int result = key ? update_key_grab(client, id, detail, core, remove, events) :
                update_button_grab(window, (struct x11_button_grab){
                    .client = client, .modifiers = core, .button = detail,
                    .owner_events = !remove && in[29], .xi_events = events,
                }, remove);
            if (result && out) {
                uint8_t *item = out + 32 + 8 * failed++;
                put32(client, item, mod);
                item[4] = result == BadAccess ? XIAlreadyGrabbed : XIGrabFrozen;
                memset(item + 5, 0, 3);
            }
        }
        if (out) {
            out[1] = in[1];
            put32(client, out + 4, failed * 2);
            put16(client, out + 8, failed);
            client->output_size += failed * 8;
        }
        return;
    }
    case X_XIGrabDevice:
    case X_XIUngrabDevice: {
        bool grab = in[1] == X_XIGrabDevice;
        if (grab ? (size < 24 || size != 24u + 4u * get16(client, in + 22)) : size != 12)
            break;
        unsigned device = get16(client, in + (grab ? 16 : 8));
        if (device != 2 && device != 3) {
            error = 162;
            break;
        }
        /* Both request families operate on the same seat and grab state. */
        uint8_t core[24] = {0};
        uint32_t mask = 0;
        if (!grab) {
            memcpy(core + 4, in + 4, 4);
        } else {
            core[1] = in[20];
            memcpy(core + 4, in + 4, 4);
            if (size >= 28)
                mask = xi_read_mask(in + 24);
            if (device == 2) {
                core[10] = in[18];
                core[11] = in[19];
                memcpy(core + 16, in + 12, 4);
                memcpy(core + 20, in + 8, 4);
            } else {
                memcpy(core + 8, in + 8, 4);
                core[12] = in[19];
                core[13] = in[18];
            }
        }
        if (device == 2)
            pointer_grab_request(client, grab ? X_GrabPointer : X_UngrabPointer, core);
        else
            keyboard_grab_request(client, grab ? X_GrabKeyboard : X_UngrabKeyboard, core);
        if (grab && client->output[0] == 1) {
            uint8_t status = client->output[1];
            client->output[8] = status;
            client->output[1] = X_XIGrabDevice;
            if (status == GrabSuccess) {
                if (device == 2) {
                    struct x11_window *window = get32(client, in + 4) == X11_ROOT ?
                        client->server->root_grab_window : find_window(client->server, get32(client, in + 4));
                    window->active_grab.xi_events = mask;
                } else {
                    client->server->xi_keyboard_events = mask;
                }
            }
        } else if (grab && client->output[0] == 0) {
            client->output[10] = X11_XINPUT;
            put16(client, client->output + 8, in[1]);
        }
        return;
    }
    case X_XIWarpPointer:
        if (size != 36)
            break;
        if (get16(client, in + 32) != 2) {
            error = 162;
            break;
        }
        warp_pointer(client);
        return;
    case X_XIQueryPointer:
        if (size != 12)
            break;
        if (get16(client, in + 8) != 2) {
            error = 162;
            break;
        }
        query_pointer(client, get32(client, in + 4));
        return;
    case X_XIGetProperty:
        if (size != 24)
            break;
        packet(client, 1)[1] = in[1];
        return;
    case X_XIChangeCursor: {
        if (size != 16)
            break;
        uint32_t id = get32(client, in + 4), cursor = get32(client, in + 8);
        struct x11_window *window = id == X11_ROOT ? client->server->root_grab_window :
            find_window(client->server, id);
        struct x11_cursor_resource *resource = find_cursor(client->server, cursor);
        if (!window || (cursor && !resource)) {
            error = !window ? BadWindow : BadCursor;
            break;
        }
        window->view.cursor_name = resource ? resource->name : NULL;
        x12_export_schedule(client->server->export);
        x12_update_cursor(client->server->compositor);
        return;
    }
    case X_XIQueryDevice:
        if (size != 8)
            break;
        if (get16(client, in + 4) > 5) {
            error = 162;
            break;
        }
        xi_devices(client, get16(client, in + 4));
        return;
    case X_XIGetClientPointer:
    case X_XIListProperties: {
        if (size != 8)
            break;
        uint8_t *out = packet(client, 1);
        out[1] = in[1];
        if (in[1] == X_XIGetClientPointer) {
            out[8] = 1;
            put16(client, out + 10, 2);
        }
        return;
    }
    case X_ListInputDevices: {
        if (size != 4)
            break;
        /* Device descriptors, class records, then length-prefixed names. */
        static const char names[] = "\013X12 pointer\014X12 keyboard";
        size_t bytes = padded(28 + sizeof(names) - 1);
        uint8_t *out = packet(client, 1);
        out[1] = in[1];
        put32(client, out + 4, bytes / 4);
        out[8] = 2;
        uint8_t *data = out + 32;
        memset(data, 0, bytes);
        data[4] = 2;
        data[5] = 1;
        data[6] = IsXPointer;
        data[12] = 3;
        data[13] = 1;
        data[14] = IsXKeyboard;
        data[16] = ButtonClass;
        data[17] = 4;
        put16(client, data + 18, 9);
        data[20] = KeyClass;
        data[21] = 8;
        data[22] = X11_MIN_KEYCODE;
        data[23] = X11_MAX_KEYCODE;
        put16(client, data + 24, X11_KEYCODE_COUNT);
        memcpy(data + 28, names, sizeof(names) - 1);
        client->output_size += bytes;
        return;
    }
    case X_XIGetSelectedEvents:
    case X_XISelectEvents: {
        bool query = in[1] == X_XIGetSelectedEvents;
        if (query ? size != 8 : size < 12)
            break;
        uint32_t id = get32(client, in + 4);
        struct x11_window *window = find_window(client->server, id);
        if (!window && id != X11_ROOT) {
            error = BadWindow;
            break;
        }
        uint32_t *target = window ? window->xi_masks[client->slot] : client->xi_masks;
        if (query) {
            uint8_t *out = packet(client, 1);
            out[1] = in[1];
            unsigned count = 0;
            for (unsigned device = 0; device < 6; ++device) {
                if (!target[device])
                    continue;
                uint8_t *entry = out + 32 + 8 * count++;
                put16(client, entry, device);
                put16(client, entry + 2, 1);
                for (unsigned j = 0; j < 4; ++j)
                    entry[4 + j] = target[device] >> (8 * j);
            }
            put16(client, out + 8, count);
            put32(client, out + 4, count * 2);
            client->output_size += 8 * count;
            return;
        }
        uint32_t masks[6];
        memcpy(masks, target, sizeof(masks));
        size_t offset = 12;
        unsigned count = get16(client, in + 8);
        for (unsigned i = 0; i < count; ++i) {
            if (size - offset < 4)
                goto invalid;
            unsigned device = get16(client, in + offset);
            size_t bytes = 4u * get16(client, in + offset + 2);
            offset += 4;
            if (bytes > size - offset)
                goto invalid;
            if (device >= 6) {
                error = BadValue;
                goto invalid;
            }
            masks[device] = bytes ? xi_read_mask(in + offset) : 0;
            offset += bytes;
        }
        if (offset != size)
            break;
        memcpy(target, masks, sizeof(masks));
        return;
    }
    default:
        error = BadRequest;
    }
invalid:
    request_error(client, X11_XINPUT, error, 0);
    put16(client, client->output + 8, in[1]);
}

#include "render.inc"

static void request(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint8_t opcode = in[0];
    client->sequence++;
    switch (opcode) {
    case X11_RENDER:
        render_request(client, size);
        return;
    case X11_XKB:
        xkb_request(client, size);
        return;
    case X11_XINPUT:
        xinput_request(client, size);
        return;
    case X11_SHM:
        shm_request(client, size);
        return;
    case X11_XRES:
        xres_request(client, size);
        return;
    case X11_DRI3:
        if (client->server->render_node[0]) {
            dri3_request(client, size);
            return;
        }
        break;
    case X11_PRESENT:
        present_request(client, size);
        return;
    case X11_GLX:
        glx_request(client, size);
        return;
    case X11_SYNC:
        if (client->server->sync_enabled)
            sync_request(client, size);
        else
            request_error(client, opcode, BadRequest, 0);
        return;
    case X11_RANDR:
        randr_request(client, size);
        return;
    case X_CreateColormap:
        if (size == 16) {
            uint32_t id = get32(client, in + 4), window = get32(client, in + 8);
            uint32_t visual = get32(client, in + 12);
            if (in[1] > AllocAll)
                request_error(client, opcode, BadValue, in[1]);
            else if (!resource_id_available(client, id))
                request_error(client, opcode, BadIDChoice, id);
            else if (window != X11_ROOT && !find_window(client->server, window))
                request_error(client, opcode, BadWindow, window);
            else if ((visual != X11_VISUAL && visual != X11_SINGLE_VISUAL) || in[1] == AllocAll)
                request_error(client, opcode, BadMatch, visual);
            else {
                for (size_t i = 0; i < 32; ++i) {
                    if (!client->colormaps[i]) {
                        client->colormaps[i] = id;
                        return;
                    }
                }
                request_error(client, opcode, BadAlloc, id);
            }
            return;
        }
        break;
    case X_FreeColormap:
        if (size == 8) {
            uint32_t id = get32(client, in + 4);
            if (id == X11_COLORMAP)
                return;
            uint32_t *map = find_colormap(client->server, id);
            if (!map)
                request_error(client, opcode, BadColor, id);
            else {
                *map = 0;
                struct x11_window *window;
                wl_list_for_each(window, &client->server->windows, link)
                    if (window->colormap == id)
                        window->colormap = None;
            }
            return;
        }
        break;
    case X_InstallColormap:
    case X_UninstallColormap:
        if (size == 8) {
            uint32_t colormap = get32(client, in + 4);
            if (!valid_colormap(client->server, colormap))
                request_error(client, opcode, BadColor, colormap);
            return;
        }
        break;
    case X_SetCloseDownMode:
        if (size != 4) break;
        if (in[1] > RetainTemporary)
            request_error(client, opcode, BadValue, in[1]);
        else
            client->close_down_mode = in[1];
        return;
    case X_KillClient: {
        if (size != 8) break;
        uint32_t id = get32(client, in + 4);
        if (id != AllTemporary) {
            struct x11_pixmap *target = find_pixmap(client->server, id);
            if (!target || !target->retained) {
                request_error(client, opcode, BadValue, id);
                return;
            }
        }
        struct x11_pixmap *item, *next;
        wl_list_for_each_safe(item, next, &client->server->pixmaps, link) {
            if (!item->retained) continue;
            if (id == AllTemporary ? item->retained != RetainTemporary :
                (item->id >> 20) != (id >> 20)) continue;
            client->server->slots[(item->id >> 20) - 1] = false;
            pixmap_release_id(item);
        }
        return;
    }
    case X_NoOperation:
        return;
    case X_ForceScreenSaver:
        if (size == 4) {
            if (in[1] != ScreenSaverActive && in[1] != ScreenSaverReset)
                request_error(client, opcode, BadValue, in[1]);
            else if (!x12_screen_saver_set(client->server->compositor,
                                          in[1] == ScreenSaverActive))
                request_error(client, opcode, BadAlloc, 0);
            return;
        }
        break;
    case X_AllocColor:
    case X_AllocNamedColor:
    case X_LookupColor:
    case X_QueryColors:
    case X_FreeColors:
        if ((opcode == X_AllocColor && size == 16) ||
            (opcode == X_QueryColors && size >= 8) ||
            ((opcode == X_AllocNamedColor || opcode == X_LookupColor || opcode == X_FreeColors) &&
             size >= 12)) {
            color_request(client, opcode, size);
            return;
        }
        break;
    case X_GetPointerMapping:
        if (size == 4) {
            uint8_t *out = packet(client, 1);
            out[1] = 9;
            put32(client, out + 4, 3);
            memset(out + 32, 0, 12);
            for (unsigned i = 0; i < 9; ++i)
                out[32 + i] = i + 1;
            client->output_size = 44;
            return;
        }
        break;
    case X_GetKeyboardMapping:
    case X_GetModifierMapping:
        if (size == (opcode == X_GetKeyboardMapping ? 8 : 4)) {
            keyboard_request(client, opcode);
            return;
        }
        break;
    case X_ChangeActivePointerGrab:
        if (size == 16) {
            uint32_t cursor_id = get32(client, in + 4);
            struct x11_cursor_resource *cursor = find_cursor(client->server, cursor_id);
            if (cursor_id && !cursor) {
                request_error(client, opcode, BadCursor, cursor_id);
                return;
            }
            struct x12_server *compositor = client->server->compositor;
            struct x11_window *window = client->server->export_pointer_grab;
            if (compositor->pointer_grab)
                window = wl_container_of(compositor->pointer_grab, window, view);
            if (window && window->active_grab.client == client) {
                window->active_grab.mask = get16(client, in + 12);
                window->view.grab_cursor_name = cursor ? cursor->name : NULL;
                x12_export_schedule(client->server->export);
                x12_update_cursor(compositor);
            }
            return;
        }
        break;
    case X_GrabKeyboard:
    case X_UngrabKeyboard:
        if (size == (opcode == X_GrabKeyboard ? 16 : 8)) {
            keyboard_grab_request(client, opcode, in);
            return;
        }
        break;
    case X_GrabKey:
    case X_UngrabKey:
        if (size == (opcode == X_GrabKey ? 16 : 12)) {
            key_grab_request(client, opcode);
            return;
        }
        break;
    case X_AllowEvents:
        if (size == 8) {
            if (in[1] > SyncBoth) {
                request_error(client, opcode, BadValue, in[1]);
                return;
            }
            struct x12_x11 *server = client->server;
            uint32_t now = (uint32_t)monotonic_ms();
            uint32_t time = get32(client, in + 4);
            if (!time)
                time = now;
            if (server->sync_pointer_grab && server->sync_pointer_owner == client &&
                server->pointer_frozen && (int32_t)(time - server->sync_pointer_time) >= 0 &&
                (int32_t)(time - now) <= 0 &&
                (in[1] == AsyncPointer || in[1] == SyncPointer || in[1] == ReplayPointer)) {
                if (in[1] == ReplayPointer) {
                    struct x11_window *window = server->sync_pointer_grab;
                    if (!window->active_grab.synchronous)
                        return;
                    /* Ordinary click: replay the press once, bypassing the
                     * passive grab, then deliver any buffered motion/release. */
                    server->pointer_frozen = server->pointer_freeze_on_button = false;
                    window->active_grab = (struct x11_button_grab){0};
                    dispatch_window_input(&window->view, &server->passive_press, true);
                    server->sync_pointer_grab = NULL;
                    server->sync_pointer_owner = NULL;
                    drain_pointer_events(server, &server->frozen_pointer_events);
                    return;
                }
                server->pointer_frozen = false;
                server->pointer_freeze_on_button = in[1] == SyncPointer;
                drain_pointer_events(server, &server->frozen_pointer_events);
                if (!server->pointer_freeze_on_button) {
                    server->sync_pointer_grab = NULL;
                    server->sync_pointer_owner = NULL;
                    server->keyboard_pointer_freeze = false;
                }
            }
            return;
        }
        break;
    case X_GrabServer:
    case X_UngrabServer:
        if (size == 4) {
            if (opcode == X_GrabServer)
                set_server_grab(client->server, client);
            else if (client->server->server_grab_owner == client)
                set_server_grab(client->server, NULL);
            return;
        }
        break;
    case X_GrabPointer:
    case X_UngrabPointer:
        if (size == (opcode == X_GrabPointer ? 24 : 8)) {
            pointer_grab_request(client, opcode, in);
            return;
        }
        break;
    case X_GrabButton:
    case X_UngrabButton:
        if (size == (opcode == X_GrabButton ? 24 : 12)) {
            button_grab_request(client, opcode);
            return;
        }
        break;
    case X_ConvertSelection:
        if (size == 24) {
            convert_selection(client);
            return;
        }
        break;
    case X_SetSelectionOwner:
    case X_GetSelectionOwner:
        if (size == (opcode == X_SetSelectionOwner ? 16 : 8)) {
            selection_request(client, opcode);
            return;
        }
        break;
    case X_SendEvent:
        if (size == 44) {
            send_event_request(client);
            return;
        }
        break;
    case X_Bell:
        if (size == 4) {
            int volume = (int8_t)in[1];
            if (volume < -100 || volume > 100)
                request_error(client, opcode, BadValue, (uint32_t)volume);
            /* The nested output has no audible bell device. */
            return;
        }
        break;
    case X_WarpPointer:
        if (size == 24) {
            warp_pointer(client);
            return;
        }
        break;
    case X_TranslateCoords:
        if (size == 16) {
            translate_coordinates(client);
            return;
        }
        break;
    case X_QueryKeymap:
        if (size == 4) {
            uint8_t *out = packet(client, 1);
            put32(client, out + 4, 2);
            memset(out + 8, 0, 32);
            client->output_size = 40;
            uint32_t keys[KEY_CNT];
            size_t count = x12_pressed_keys(client->server->compositor, keys, KEY_CNT);
            for (size_t i = 0; i < count; ++i) {
                if (keys[i] > X11_MAX_KEYCODE - X11_MIN_KEYCODE) continue;
                uint32_t code = keys[i] + X11_MIN_KEYCODE;
                out[8 + code / 8] |= 1u << (code % 8);
            }
            return;
        }
        break;
    case X_QueryPointer:
        if (size == 8) {
            query_pointer(client, get32(client, in + 4));
            return;
        }
        break;
    case X_SetInputFocus:
        if (size == 12) {
            set_input_focus(client);
            return;
        }
        break;
    case X_GetInputFocus:
        if (size == 4) {
            struct x12_window *focused = client->server->compositor->focused;
            uint8_t *out = packet(client, 1);
            if (client->server->export_focus) {
                put32(client, out + 8, client->server->export_focus);
            } else if (focused && focused->x11_proxy) {
                put32(client, out + 8, focused->x11_proxy->id);
            } else if (focused && focused->input == window_input) {
                struct x11_window *window = wl_container_of(focused, window, view);
                put32(client, out + 8, window->id);
            }
            return;
        }
        break;
    case X11_BIG_REQUESTS:
        if (in[1] != 0) {
            request_error(client, opcode, BadRequest, 0);
            return;
        }
        if (size != 4) break;
        client->big_requests = true;
        put32(client, packet(client, 1) + 8, X11_MAX_BIG_REQUEST / 4);
        return;
    case X_ListExtensions:
        if (size == 4) {
            uint8_t *out = packet(client, 1);
            bool sync = client->server->sync_enabled;
            static const char names[] = "\006RENDER\011XKEYBOARD\017XInputExtension\007MIT-SHM\012X-Resource\007Present\003GLX\005RANDR\014BIG-REQUESTS\004SYNC";
            size_t bytes = sizeof(names) - 1 - (sync ? 0 : 5);
            out[1] = sync ? 10 : 9;
            memcpy(out + 32, names, bytes);
            if (client->server->render_node[0]) {
                memcpy(out + 32 + bytes, "\004DRI3", 5);
                bytes += 5;
                ++out[1];
            }
            put32(client, out + 4, padded(bytes) / 4);
            memset(out + 32 + bytes, 0, padded(bytes) - bytes);
            client->output_size += padded(bytes);
            return;
        }
        break;
    case X_QueryExtension:
        if (size >= 8 && size == 8 + padded(get16(client, in + 4))) {
            uint8_t *out = packet(client, 1);
            if (get16(client, in + 4) == 12 && !memcmp(in + 8, "BIG-REQUESTS", 12)) {
                out[8] = 1;
                out[9] = X11_BIG_REQUESTS;
            } else if (get16(client, in + 4) == 6 && !memcmp(in + 8, "RENDER", 6)) {
                out[8] = 1;
                out[9] = X11_RENDER;
                out[11] = X11_RENDER_ERROR;
            } else if (get16(client, in + 4) == 9 && !memcmp(in + 8, "XKEYBOARD", 9)) {
                out[8] = 1;
                out[9] = X11_XKB;
                out[10] = X11_XKB_EVENT;
                out[11] = 170;
            } else if (get16(client, in + 4) == 15 && !memcmp(in + 8, "XInputExtension", 15)) {
                out[8] = 1;
                out[9] = X11_XINPUT;
                out[10] = 102;
                out[11] = 162;
            } else if (get16(client, in + 4) == 5 && !memcmp(in + 8, "RANDR", 5)) {
                out[8] = 1;
                out[9] = X11_RANDR;
                out[10] = X11_RANDR_EVENT;
                out[11] = X11_RANDR_ERROR;
            } else if (get16(client, in + 4) == 7 && !memcmp(in + 8, SHMNAME, 7)) {
                out[8] = 1;
                out[9] = X11_SHM;
                out[10] = X11_SHM_EVENT;
                out[11] = X11_SHM_ERROR;
            } else if (get16(client, in + 4) == 10 && !memcmp(in + 8, XRES_NAME, 10)) {
                out[8] = 1;
                out[9] = X11_XRES;
            } else if (get16(client, in + 4) == 7 && !memcmp(in + 8, "Present", 7)) {
                out[8] = 1;
                out[9] = X11_PRESENT;
            } else if (client->server->render_node[0] && get16(client, in + 4) == 4 &&
                       !memcmp(in + 8, DRI3_NAME, 4)) {
                out[8] = 1;
                out[9] = X11_DRI3;
            } else if (get16(client, in + 4) == 3 && !memcmp(in + 8, "GLX", 3)) {
                out[8] = 1;
                out[9] = X11_GLX;
                out[10] = X11_GLX_EVENT;
                out[11] = X11_GLX_ERROR;
            } else if (client->server->sync_enabled && get16(client, in + 4) == 4 &&
                       !memcmp(in + 8, "SYNC", 4)) {
                out[8] = 1;
                out[9] = X11_SYNC;
                out[10] = X11_SYNC_EVENT;
                out[11] = X11_SYNC_ERROR;
            }
            return;
        }
        break;
    case X_QueryBestSize:
        if (size == 12) {
            uint32_t drawable = get32(client, in + 4);
            uint16_t width = get16(client, in + 8);
            uint16_t height = get16(client, in + 10);
            if (in[1] > StippleShape)
                request_error(client, opcode, BadValue, in[1]);
            else if (drawable != X11_ROOT)
                request_error(client, opcode, BadDrawable, drawable);
            else {
                if (in[1] == CursorShape) {
                    if (width > 64)
                        width = 64;
                    if (height > 64)
                        height = 64;
                }
                uint8_t *out = packet(client, 1);
                put16(client, out + 8, width);
                put16(client, out + 10, height);
            }
            return;
        }
        break;
    case X_CreateWindow:
        if (size >= 32) {
            create_window(client, size);
            return;
        }
        break;
    case X_ChangeWindowAttributes:
        if (size >= 12) {
            change_window_attributes(client, size);
            return;
        }
        break;
    case X_ConfigureWindow:
        if (size >= 12) {
            configure_window(client, size);
            return;
        }
        break;
    case X_ReparentWindow:
        if (size == 16) {
            reparent_request(client);
            return;
        }
        break;
    case X_ChangeSaveSet:
        if (size == 8) {
            save_set_request(client);
            return;
        }
        break;
    case X_CirculateWindow:
    case X_DestroySubwindows:
    case X_MapSubwindows:
    case X_UnmapSubwindows:
        if (size == 8) {
            subwindows_request(client, opcode, get32(client, in + 4));
            return;
        }
        break;
    case X_MapWindow:
    case X_UnmapWindow:
    case X_DestroyWindow:
        if (size == 8) {
            window_request(client, opcode, get32(client, in + 4));
            return;
        }
        break;
    case X_CopyArea:
    case X_CopyPlane:
        if (size == (opcode == X_CopyArea ? 28 : 32)) {
            copy_area(client, opcode);
            return;
        }
        break;
    case X_ClearArea:
        if (size == 16) {
            clear_area(client);
            return;
        }
        break;
    case X_PolyPoint:
    case X_PolyLine:
    case X_PolySegment:
        if (size >= 12 && (opcode != X_PolySegment || (size - 12) % 8 == 0)) {
            poly_edges(client, opcode, size);
            return;
        }
        break;
    case X_FillPoly:
        if (size >= 16) {
            fill_polygon(client, size);
            return;
        }
        break;
    case X_PolyFillArc:
        if (size >= 12 && (size - 12) % 12 == 0) {
            fill_arcs(client, size);
            return;
        }
        break;
    case X_PolyRectangle:
        if (size >= 12 && (size - 12) % 8 == 0) {
            outline_rectangles(client, size);
            return;
        }
        break;
    case X_PolyFillRectangle:
        if (size >= 12 && (size - 12) % 8 == 0) {
            fill_rectangles(client, size);
            return;
        }
        break;
    case X_GetImage:
        if (size == 20) {
            get_image(client, NULL);
            return;
        }
        break;
    case X_PutImage:
        if (size >= 24) {
            put_image(client, size, NULL);
            return;
        }
        break;
    case X_CreateCursor:
    case X_CreateGlyphCursor:
    case X_RecolorCursor:
    case X_FreeCursor:
        if (((opcode == X_CreateGlyphCursor || opcode == X_CreateCursor) && size == 32) ||
            (opcode == X_RecolorCursor && size == 20) ||
            (opcode == X_FreeCursor && size == 8)) {
            cursor_request(client, opcode);
            return;
        }
        break;
    case X_ListFonts:
    case X_ListFontsWithInfo:
        if (size >= 8 && size == 8 + padded(get16(client, in + 6))) {
            static const char *const names[] = {
                "fixed", "6x13", "5x7", "10x20", "nil2",
                "-misc-fixed-medium-r-semicondensed--13-120-75-75-c-60-iso8859-1",
            };
            const char *matched[sizeof(names) / sizeof(*names)];
            const struct x11_bitmap_font *fonts[sizeof(names) / sizeof(*names)];
            size_t length = get16(client, in + 6);
            unsigned maximum = get16(client, in + 4), count = 0;
            char pattern[256];
            if (length < sizeof(pattern)) {
                memcpy(pattern, in + 8, length);
                pattern[length] = 0;
                for (size_t i = 0; i < sizeof(names) / sizeof(*names) && count < maximum; ++i) {
                    if (fnmatch(pattern, names[i], FNM_CASEFOLD))
                        continue;
                    int index = x11_font_index(names[i], strlen(names[i]));
                    if (index < 0 || !x11_bitmap_font_load(&client->server->fonts[index], index))
                        continue;
                    matched[count] = names[i];
                    fonts[count++] = &client->server->fonts[index];
                }
            }
            if (opcode == X_ListFontsWithInfo) {
                client->output_size = 0;
                for (unsigned i = 0; i <= count; ++i) {
                    size_t len = i < count ? strlen(matched[i]) : 0;
                    size_t reply_size = 60 + padded(len);
                    uint8_t *out = client->output + client->output_size;
                    memset(out, 0, reply_size);
                    out[0] = 1;
                    out[1] = len;
                    put16(client, out + 2, client->sequence);
                    put32(client, out + 4, (reply_size - 32) / 4);
                    if (i < count) {
                        write_font_metrics(client, out, fonts[i]);
                        put32(client, out + 56, count - i - 1);
                        memcpy(out + 60, matched[i], len);
                    }
                    client->output_size += reply_size;
                }
            } else {
                uint8_t *out = packet(client, 1);
                for (unsigned i = 0; i < count; ++i) {
                    size_t len = strlen(matched[i]);
                    out[client->output_size++] = len;
                    memcpy(out + client->output_size, matched[i], len);
                    client->output_size += len;
                }
                size_t end = padded(client->output_size);
                memset(out + client->output_size, 0, end - client->output_size);
                client->output_size = end;
                put32(client, out + 4, (end - 32) / 4);
                put16(client, out + 8, count);
            }
            return;
        }
        break;
    case X_OpenFont:
    case X_CloseFont:
    case X_QueryFont:
    case X_QueryTextExtents:
        if ((opcode == X_OpenFont && size >= 12) ||
            (opcode == X_QueryTextExtents && size >= 8) ||
            ((opcode == X_CloseFont || opcode == X_QueryFont) && size == 8)) {
            font_request(client, opcode, size);
            return;
        }
        break;
    case X_PolyText8:
    case X_PolyText16:
        if (size >= 16) {
            poly_text(client, opcode, size);
            return;
        }
        break;
    case X_ImageText8:
    case X_ImageText16:
        if (size >= 16) {
            image_text(client, opcode, size);
            return;
        }
        break;
    case X_SetClipRectangles:
        if (size >= 12 && (size - 12) % 8 == 0) {
            set_clip_rectangles(client, size);
            return;
        }
        break;
    case X_ChangeGC:
        if (size >= 12) {
            change_gc(client, size);
            return;
        }
        break;
    case X_CreatePixmap:
    case X_FreePixmap:
        if (size == (opcode == X_CreatePixmap ? 16 : 8)) {
            pixmap_request(client, opcode);
            return;
        }
        break;
    case X_CreateGC:
        if (size >= 16) {
            create_gc(client, size);
            return;
        }
        break;
    case X_FreeGC:
        if (size == 8) {
            free_gc(client, get32(client, in + 4));
            return;
        }
        break;
    case X_InternAtom:
        if (size >= 8) {
            intern_atom(client, size);
            return;
        }
        break;
    case X_GetAtomName:
        if (size == 8) {
            atom_name(client, get32(client, in + 4));
            return;
        }
        break;
    case X_ChangeProperty:
    case X_GetProperty:
    case X_DeleteProperty:
    case X_ListProperties:
        if ((opcode == X_ChangeProperty && size >= 24) ||
            (opcode == X_GetProperty && size == 24) ||
            (opcode == X_DeleteProperty && size == 12) ||
            (opcode == X_ListProperties && size == 8)) {
            property_request(client, opcode, size);
            return;
        }
        break;
    case X_GetGeometry:
    case X_QueryTree:
    case X_GetWindowAttributes:
        if (size == 8) {
            uint32_t id = get32(client, in + 4);
            struct x11_window *window = find_window(client->server, id);
            struct x11_pixmap *pixmap = opcode == X_GetGeometry ?
                find_pixmap(client->server, id) : NULL;
            if (id != X11_ROOT && !window && !pixmap) {
                request_error(client, opcode,
                              opcode == X_GetGeometry ? BadDrawable : BadWindow, id);
                return;
            }
            uint8_t *out = packet(client, 1);
            if (opcode == X_GetWindowAttributes) {
                client->output_size = 44;
                memset(out + 32, 0, 12);
                put32(client, out + 4, 3);
                put32(client, out + 8, window && window->input_only ? 0 :
                      window && window->visual ? window->visual : X11_VISUAL);
                put16(client, out + 12, window && window->input_only ? InputOnly : InputOutput);
                out[14] = window ? window->bit_gravity : ForgetGravity;
                out[15] = window ? window->win_gravity : NorthWestGravity;
                put32(client, out + 16, UINT32_MAX);
                out[25] = 1;
                out[26] = !window || window_viewable(window) ? IsViewable :
                          window->mapped ? IsUnviewable : IsUnmapped;
                out[27] = window && window->override_redirect;
                put32(client, out + 28, window && window->input_only ? None :
                    window && window->colormap ? window->colormap : X11_COLORMAP);
                if (window) {
                    put32(client, out + 32, window_event_mask(window));
                    put32(client, out + 36, window->events[client->slot]);
                    put16(client, out + 40, window->dont_propagate);
                } else {
                    put32(client, out + 32, root_event_mask(client->server));
                    put32(client, out + 36, client->root_events);
                }
            } else if (opcode == X_GetGeometry) {
                put32(client, out + 8, X11_ROOT);
                out[1] = pixmap ? pixmap->depth : window && window->input_only ? 0 : 24;
                if (window) {
                    put16(client, out + 12, (uint16_t)window->x);
                    put16(client, out + 14, (uint16_t)window->y);
                    put16(client, out + 20, window->border_width);
                }
                put16(client, out + 16, window ? window->width : pixmap ? pixmap->width : client->server->width);
                put16(client, out + 18, window ? window->height : pixmap ? pixmap->height : client->server->height);
            } else if (opcode == X_QueryTree) {
                put32(client, out + 8, X11_ROOT);
                if (window)
                    put32(client, out + 12, window->parent ? window->parent->id : X11_ROOT);
                unsigned count = 0;
                struct x11_window *child;
                wl_list_for_each(child, children_of(client->server, window), sibling) {
                    put32(client, out + client->output_size, child->id);
                    client->output_size += 4;
                    count++;
                }
                put32(client, out + 4, count);
                put16(client, out + 16, count);
            }
            return;
        }
        break;
    default:
        request_error(client, opcode, BadRequest, 0);
        return;
    }
    request_error(client, opcode, BadLength, 0);
}

/* Read one message at a time so pipelining cannot grow the reply queue. */
static int read_until(struct x11_client *client, size_t size)
{
    if (client->input_size >= size) return 1;
    if (!client->incoming && size > client->input_capacity) {
        size_t capacity = client->input_capacity ? client->input_capacity : 4096;
        while (capacity < size) capacity *= 2;
        size_t extra = capacity - client->input_capacity;
        if (extra > 256 * 1024 * 1024 - client->server->input_bytes) return -1;
        uint8_t *input = realloc(client->input, capacity);
        if (!input) return -1;
        client->input = input;
        client->server->input_bytes += extra;
        client->input_capacity = capacity;
    }
    /* Leave the socket readable for the next dispatch when a large
     * request would otherwise monopolize input processing. */
    size_t limit = client->input_size + 512 * 1024;
    if (limit > size) limit = size;
    while (client->input_size < limit) {
        uint8_t *dst = client->incoming ?
            (uint8_t *)client->incoming->data + (client->input_size - X11_BIG_IMAGE_HEADER) :
            client->input + client->input_size;
        size_t bytes = limit - client->input_size;
        ssize_t count = client->server->render_node[0] && client->established &&
                (client->input_size < 4 || client->input[0] == X11_DRI3) ?
            receive_with_fd(client, dst, bytes) : recv(client->fd, dst, bytes, 0);
        if (count > 0) {
            client->input_size += (size_t)count;
        } else if (count == 0) {
            return -1;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        } else if (errno != EINTR) {
            return -1;
        }
    }
    return client->input_size == size;
}

static int read_message(struct x11_client *client)
{
    int result = read_until(client, client->established ? 4 : 12);
    if (result <= 0) return result;
    const uint8_t *in = client->input;
    bool extended = false;
    size_t size;
    if (client->established) {
        size = (size_t)get16(client, in + 2) * 4;
        if (!size) {
            uint32_t words = 0;
            if (client->big_requests) {
                result = read_until(client, 8);
                if (result <= 0) return result;
                words = get32(client, client->input + 4);
            }
            if (words < 2 || words > X11_MAX_BIG_REQUEST / 4) {
                client->sequence++;
                request_error(client, client->input[0], BadLength, 0);
                client->closing = true;
                return 1;
            }
            extended = true;
            size = (size_t)words * 4;
        }
    } else {
        if (in[0] != 'B' && in[0] != 'l')
            return -1;
        client->big_endian = in[0] == 'B';
        size = 12 + padded(get16(client, in + 6)) + padded(get16(client, in + 8));
    }
    if (extended && size > X11_MAX_REQUEST && client->input[0] == X_PutImage &&
        client->input[1] == ZPixmap && client->input_size < X11_BIG_IMAGE_HEADER) {
        result = read_until(client, X11_BIG_IMAGE_HEADER);
        if (result <= 0) return result;
        begin_image(client, size);
    }
    result = read_until(client, size);
    if (result <= 0)
        return result;

    in = client->input;
    if (extended) {
        /* Hide the extra length word from the core and extension decoders
         * without moving the payload. They use the decoded byte count. */
        memcpy(client->input + 4, client->input, 4);
        client->input += 4;
        request(client, size - 4);
        client->input -= 4;
        discard_incoming(client);
        /* Large ordinary requests can otherwise pin the connection's peak
         * allocation indefinitely. Reusable image pages are separate. */
        if (client->input_capacity > 2 * 1024 * 1024) {
            client->server->input_bytes -= client->input_capacity;
            free(client->input);
            client->input = NULL;
            client->input_capacity = 0;
        }
    } else if (client->established) {
        request(client, size);
    } else if (get16(client, in + 2) == 11 && get16(client, in + 4) == 0) {
        client->established = true;
        setup_reply(client);
    } else {
        setup_failure(client);
    }
    if (client->received_fd >= 0) {
        close(client->received_fd);
        client->received_fd = -1;
    }
    client->input_size = 0;
    return 1;
}

/* A short write keeps its place in the stream. Never read a new request
 * into a client with a pending reply or destroy a client inside input dispatch. */
static int drain_output(struct x11_client *client)
{
    while (client->output_sent < client->output_size) {
        ssize_t n = client->reply_fd >= 0 ? send_with_fd(client) :
            send(client->fd, client->output + client->output_sent,
                 client->output_size - client->output_sent, MSG_NOSIGNAL);
        if (n > 0) client->output_sent += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        else return -1;
    }
    reset_output(client);
    return 1;
}

void x12_x11_flush_input(struct x12_x11 *server)
{
    if (!server) return;
    struct x11_client *client, *next;
    wl_list_for_each_safe(client, next, &server->event_clients, event_link) {
        /* Leave slow readers and bulk replies to the writable callback. */
        if (!client->source || client->closing || client->output_sent ||
            client->output_size > 16384) continue;
        if (drain_output(client) == 1) update_client_interest(client);
    }
}

static int client_ready(int fd, uint32_t mask, void *data)
{
    (void)fd;
    struct x11_client *client = data;
    if ((mask & WL_EVENT_ERROR) ||
        (!client_requests_allowed(client) && (mask & WL_EVENT_HANGUP)))
        goto disconnect;

    /* Yield between requests so one busy renderer cannot monopolize input. */
    const uint64_t deadline = monotonic_ns() + 125000; /* 0.125 ms */
    for (unsigned processed = 0; processed < 32; ++processed) {
        int sent = drain_output(client);
        if (sent < 0) goto disconnect;
        if (!sent) break;
        if (!client_requests_allowed(client))
            break;
        if (client->closing)
            goto disconnect;
        int result = read_message(client);
        if (result < 0)
            goto disconnect;
        if (result == 0 || monotonic_ns() >= deadline)
            break;
    }
    update_client_interest(client);
    return 0;

disconnect:
    if (client->server->server_grab_owner && client->server->server_grab_owner != client) {
        wl_event_source_remove(client->source);
        client->source = NULL;
    } else {
        client_destroy(client);
    }
    return 0;
}

static int listener_ready(int fd, uint32_t mask, void *data)
{
    struct x12_x11 *server = data;
    if (!(mask & WL_EVENT_READABLE))
        return 0;
    for (unsigned accepted = 0; accepted < X11_MAX_CLIENTS; ++accepted) {
        int client_fd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (client_fd < 0)
            break;

        struct ucred peer;
        socklen_t length = sizeof(peer);
        if (server->client_count >= X11_MAX_CLIENTS) {
            wlr_log(WLR_ERROR, "X11 client limit reached (%u)", server->client_count);
            close(client_fd);
            continue;
        }
        if (getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) < 0 ||
            peer.uid != geteuid()) {
            close(client_fd);
            continue;
        }

        struct x11_client *client = calloc(1, sizeof(*client));
        if (!client) {
            close(client_fd);
            continue;
        }
        client->server = server;
        client->fd = client_fd;
        client->received_fd = client->reply_fd = -1;
        client->pid = peer.pid;
        wl_list_init(&client->event_link);
        reset_output(client);
        while (client->slot < X11_MAX_CLIENTS && server->slots[client->slot])
            client->slot++;
        if (client->slot == X11_MAX_CLIENTS) {
            close(client_fd);
            free(client);
            continue;
        }
        client->interest = client_requests_allowed(client) ? WL_EVENT_READABLE : 0;
        client->source = wl_event_loop_add_fd(server->loop, client_fd,
            client->interest, client_ready, client);
        if (!client->source) {
            close(client_fd);
            free(client);
            continue;
        }
        server->slots[client->slot] = true;
        server->client_count++;
        wl_list_insert(&server->clients, &client->link);
    }
    return 0;
}

struct x12_x11 *x12_x11_create(struct x12_server *compositor)
{
    struct x12_x11 *server = calloc(1, sizeof(*server));
    if (!server)
        return NULL;
    struct wl_event_loop *loop = wl_display_get_event_loop(compositor->display);
    server->loop = loop;
    server->compositor = compositor;
    server->debug = getenv("X12_X11_DEBUG") != NULL;
    /* Keep the in-progress SYNC interface opt-in until real window managers
     * can complete their extended resize handshake without timeouts. */
    server->sync_enabled = getenv("X12_X11_SYNC") != NULL;
    find_render_node(server);
    server->fd = server->abstract_fd = -1;
    server->display = -1;
    wl_list_init(&server->clients);
    wl_list_init(&server->event_clients);
    wl_list_init(&server->windows);
    wl_list_init(&server->roots);
    wl_list_init(&server->pending_pixels);
    wl_list_init(&server->root_properties);
    wl_list_init(&server->pixmaps);
    server->layout_change.notify = layout_changed;
    wl_signal_add(&compositor->layout.change, &server->layout_change);
    layout_changed(&server->layout_change, NULL);
    server->bridge_owner = calloc(1, sizeof(*server->bridge_owner));
    if (!server->bridge_owner)
        goto fail;
    server->bridge_owner->server = server;
    wl_list_init(&server->frozen_pointer_events);
    server->root_grab_window = calloc(1, sizeof(*server->root_grab_window));
    if (!server->root_grab_window)
        goto fail;
    server->root_grab_window->id = X11_ROOT;
    server->root_grab_window->width = server->width;
    server->root_grab_window->height = server->height;
    server->root_grab_window->background_none = true;
    server->root_grab_window->owner = server->bridge_owner;
    server->root_grab_window->view.server = compositor;
    server->root_grab_window->view.tree = compositor->windows;
    server->root_grab_window->view.input = window_input;
    server->root_grab_window->mapped = true;
    server->key_grabs = calloc(X11_MAX_KEY_GRABS, sizeof(*server->key_grabs));
    if (!server->key_grabs)
        goto fail;
    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (context) {
        server->default_keymap = xkb_keymap_new_from_names(context, NULL, 0);
        xkb_context_unref(context);
    }
    if (!server->default_keymap)
        goto fail;
    /* Advertise evdev keycodes so rules clients don't assume xfree86. */
    const char *names[] = {"XKB_DEFAULT_RULES", "XKB_DEFAULT_MODEL", "XKB_DEFAULT_LAYOUT",
                           "XKB_DEFAULT_VARIANT", "XKB_DEFAULT_OPTIONS"};
    const char *defaults[] = {"evdev", "pc105", "us", "", ""};
    char rules[2048];
    size_t used = 0;
    for (unsigned i = 0; i < 5; i++) {
        const char *value = getenv(names[i]);
        if (!value || !*value) value = defaults[i];
        size_t length = strlen(value) + 1;
        if (length > sizeof(rules) - used) goto fail;
        memcpy(rules + used, value, length);
        used += length;
    }
    if (x11_property_change(&server->property_bytes, &server->root_properties,
                            server_atom(server, "_XKB_RULES_NAMES"),
            XA_STRING, 8, PropModeReplace, (const uint8_t *)rules, used) != Success)
        goto fail;
    server->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (server->fd < 0)
        goto fail;

    server->address.sun_family = AF_UNIX;
    for (int display = 90; display < 200; ++display) {
        snprintf(server->address.sun_path, sizeof(server->address.sun_path),
                 "/tmp/.X11-unix/X%d", display);

        struct sockaddr_un abstract = {.sun_family = AF_UNIX};
        size_t length = strlen(server->address.sun_path);
        memcpy(abstract.sun_path + 1, server->address.sun_path, length);
        server->abstract_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (server->abstract_fd < 0)
            goto fail;
        if (bind(server->abstract_fd, (struct sockaddr *)&abstract,
                 offsetof(struct sockaddr_un, sun_path) + length + 1) < 0) {
            if (errno != EADDRINUSE)
                goto fail;
        } else if (bind(server->fd, (struct sockaddr *)&server->address,
                        sizeof(server->address)) == 0) {
            server->display = display;
            break;
        } else if (errno != EADDRINUSE) {
            goto fail;
        }
        close(server->abstract_fd);
        server->abstract_fd = -1;
    }
    if (server->display < 0 ||
        chmod(server->address.sun_path, S_IRUSR | S_IWUSR) < 0 ||
        listen(server->fd, X11_MAX_CLIENTS) < 0 ||
        listen(server->abstract_fd, X11_MAX_CLIENTS) < 0)
        goto fail;
    server->listener = wl_event_loop_add_fd(loop, server->fd, WL_EVENT_READABLE,
                                            listener_ready, server);
    server->abstract_listener = wl_event_loop_add_fd(loop, server->abstract_fd,
        WL_EVENT_READABLE, listener_ready, server);
    if (!server->listener || !server->abstract_listener || !clip_init(server))
        goto fail;
    return server;

fail:
    x12_x11_destroy(server);
    return NULL;
}

const char *x12_x11_export_display(const struct x12_x11 *server)
{
    return server ? x12_export_display(server->export) : NULL;
}

bool x12_x11_export_ready(const struct x12_x11 *server)
{
    return server && x12_export_ready(server->export);
}

bool x12_x11_export_session(struct x12_x11 *server, pid_t session_pid)
{
    if (!server || server->export) return false;
    /* Some X11 clients only set decoration hints if the window manager
     * has already interned the atom. */
    server_atom(server, "_MOTIF_WM_HINTS");
    uint32_t supported[] = {server_atom(server, "_NET_WM_STATE"),
                            server_atom(server, "_NET_WM_STATE_FULLSCREEN")};
    if (x11_property_change(&server->property_bytes, &server->root_properties,
            server_atom(server, "_NET_SUPPORTED"), XA_ATOM, 32, PropModeReplace,
            (const uint8_t *)supported, sizeof(supported)) != Success)
        return false;
    server->export = x12_export_create(server, server->loop, server->compositor, session_pid);
    return server->export != NULL;
}

void x12_x11_bridge_focus(struct x12_window *window, bool active)
{
    if (window->x11_proxy)
        window_activate(&window->x11_proxy->view, active);
}

bool x12_x11_has_wm(struct x12_x11 *server)
{
    return server && redirect_manager(server, NULL);
}

struct x12_window *x12_x11_root_input(struct x12_x11 *server)
{
    if (!x12_x11_has_wm(server))
        return NULL;
    return &server->root_grab_window->view;
}

static void bridge_property(struct x11_window *window, const char *name, uint32_t type,
                            uint8_t format, const void *data, size_t size)
{
    struct x12_x11 *server = window->owner->server;
    uint32_t atom;
    if (x11_atom_intern(&server->atoms, name, strlen(name), false, &atom) &&
        x11_property_change(&server->property_bytes, &window->properties, atom, type, format,
                            PropModeReplace, data, size) == Success)
        property_notify(server, window, atom, PropertyNewValue);
}

void x12_x11_update_window_title(struct x12_window *window, const char *title)
{
    struct x11_window *proxy = window->x11_proxy;
    if (!proxy)
        return;
    if (!title)
        title = "Wayland";
    size_t length = strnlen(title, 4096);
    uint32_t utf8;
    struct x12_x11 *server = proxy->owner->server;
    if (x11_atom_intern(&server->atoms, "UTF8_STRING", 11, false, &utf8))
        bridge_property(proxy, "_NET_WM_NAME", utf8, 8, title, length);
    bridge_property(proxy, "WM_NAME", 31, 8, title, length);
}

bool x12_x11_bridge_window(struct x12_x11 *server, struct x12_window *window,
                           int width, int height, const char *title, const char *app_id,
                           bool server_decorated)
{
    if (!x12_x11_has_wm(server) || server->window_count >= X11_MAX_WINDOWS ||
        width <= 0 || width > UINT16_MAX || height <= 0 || height > UINT16_MAX)
        return false;
    struct x11_window *proxy = calloc(1, sizeof(*proxy));
    if (!proxy || !x12_window_init(&proxy->view, server->compositor, NULL)) {
        free(proxy);
        return false;
    }
    proxy->id = 0x40000000u | ++server->next_bridge_id;
    proxy->owner = server->bridge_owner;
    proxy->wayland = window;
    proxy->width = width;
    proxy->height = height;
    proxy->win_gravity = NorthWestGravity;
    proxy->view.input = window_input;
    proxy->view.activate = window_activate;
    proxy->x = window->tree->node.x;
    proxy->y = window->tree->node.y;
    wl_list_init(&proxy->properties);
    wl_list_init(&proxy->pending_link);
    register_window(proxy, NULL);
    window->x11_proxy = proxy;

    wlr_scene_node_set_position(&proxy->view.tree->node, proxy->x, proxy->y);
    wlr_scene_node_reparent(&window->tree->node, proxy->view.tree);
    wlr_scene_node_set_position(&window->tree->node, 0, 0);

    uint32_t xdnd_version = 5;
    bridge_property(proxy, "XdndAware", XA_ATOM, 32, &xdnd_version, sizeof(xdnd_version));
    x12_x11_update_window_title(window, title);
    if (!app_id || !*app_id)
        app_id = "wayland";
    char class[514];
    size_t len = strnlen(app_id, 256);
    memcpy(class, app_id, len);
    class[len] = 0;
    memcpy(class + len + 1, class, len + 1);
    bridge_property(proxy, "WM_CLASS", 31, 8, class, 2 * (len + 1));
    if (!server_decorated) {
        static const char name[] = "_MOTIF_WM_HINTS";
        uint32_t atom;
        if (x11_atom_intern(&server->atoms, name, sizeof(name) - 1, false, &atom)) {
            /* MWM_HINTS_DECORATIONS with no WM decorations requested. */
            uint8_t hints[5 * 4] = {0};
            put32(server->bridge_owner, hints, 1u << 1);
            bridge_property(proxy, name, atom, 32, hints, sizeof(hints));
        }
    }
    uint32_t delete_window;
    if (x11_atom_intern(&server->atoms, "WM_DELETE_WINDOW", 16, false, &delete_window)) {
        uint8_t value[4];
        put32(server->bridge_owner, value, delete_window);
        bridge_property(proxy, "WM_PROTOCOLS", 4, 32, value, sizeof(value));
    }
    structure_event(proxy, CreateNotify);
    window_request(server->bridge_owner, X_MapWindow, proxy->id);
    return true;
}

bool x12_x11_bridge_key(struct x12_window *window, uint32_t time, uint32_t code)
{
    struct x11_window *proxy = window->x11_proxy;
    if (!proxy || code > X11_MAX_KEYCODE - X11_MIN_KEYCODE)
        return false;
    const struct x12_input_event event = {
        .kind = X12_KEYBOARD_KEY,
        .time = time,
        .code = code,
        .modifiers = x12_event_modifiers(&window->server->modifiers),
        .pressed = true,
    };
    if (!activate_key_grab(proxy, code + X11_MIN_KEYCODE,
                           core_modifiers(proxy->owner->server, event.modifiers)))
        return false;
    window_input(&proxy->view, &event);
    return true;
}

void x12_x11_unbridge_window(struct x12_window *window)
{
    if (window->x11_proxy)
        window_destroy(window->x11_proxy);
}

static void request_managed_geometry(struct x11_window *proxy, uint16_t mask,
                                    int16_t x, int16_t y, uint16_t width, uint16_t height)
{
    struct x11_client *manager = redirect_manager(proxy->owner->server, proxy->parent);
    if (!manager)
        manager = redirect_manager(proxy->owner->server, NULL);
    if (!manager)
        return;
    uint8_t *out = queue_event(manager, ConfigureRequest);
    if (!out)
        return;
    put32(manager, out + 4, proxy->parent ? proxy->parent->id : X11_ROOT);
    put32(manager, out + 8, proxy->id);
    put16(manager, out + 16, (uint16_t)x);
    put16(manager, out + 18, (uint16_t)y);
    put16(manager, out + 20, width);
    put16(manager, out + 22, height);
    put16(manager, out + 24, proxy->border_width);
    put16(manager, out + 26, mask);
}

void x12_x11_request_bridge_move(struct x12_window *window, int x, int y)
{
    struct x11_window *proxy = window->x11_proxy;
    if (!proxy)
        return;
    /* A reparented top-level requests its position in root coordinates. */
    request_managed_geometry(proxy, CWX | CWY,
        event_coordinate(x - proxy->border_width), event_coordinate(y - proxy->border_width),
        proxy->width, proxy->height);
}

/* Move the dragged edges in the same WM request as the size change. */
void x12_x11_resize_from_edges(struct x12_window *window, const struct wlr_box *initial,
                               unsigned edges, int width, int height)
{
    struct x11_window *proxy = window->x11_proxy;
    if (!proxy || width <= 0 || width > UINT16_MAX || height <= 0 || height > UINT16_MAX)
        return;
    uint16_t mask = CWWidth | CWHeight;
    double x = (double)initial->x - proxy->border_width;
    double y = (double)initial->y - proxy->border_width;
    if (edges & WLR_EDGE_LEFT) {
        x += initial->width - width;
        mask |= CWX;
    }
    if (edges & WLR_EDGE_TOP) {
        y += initial->height - height;
        mask |= CWY;
    }
    request_managed_geometry(proxy, mask, event_coordinate(x), event_coordinate(y), width, height);
}

void x12_x11_resize_bridged_window(struct x12_window *window, int width, int height)
{
    struct x11_window *proxy = window->x11_proxy;
    if (!proxy || width <= 0 || width > UINT16_MAX || height <= 0 || height > UINT16_MAX)
        return;
    request_managed_geometry(proxy, CWWidth | CWHeight, proxy->x, proxy->y, width, height);
}

int x12_x11_display_number(const struct x12_x11 *server)
{
    return server->display;
}

void x12_x11_destroy(struct x12_x11 *server)
{
    if (!server)
        return;
    x12_export_destroy(server->export);
    server->export = NULL;
    clip_destroy(server);
    server->server_grab_owner = NULL;
    struct x11_client *client, *next;
    wl_list_for_each_safe(client, next, &server->clients, link)
        client_destroy(client);
    while (!wl_list_empty(&server->windows)) {
        struct x11_window *window = wl_container_of(server->windows.next, window, link);
        window_destroy(window);
    }
    while (!wl_list_empty(&server->pixmaps)) {
        struct x11_pixmap *pixmap = wl_container_of(server->pixmaps.next, pixmap, link);
        pixmap_release_id(pixmap);
    }
    wl_list_remove(&server->layout_change.link);
    if (server->visibility_idle)
        wl_event_source_remove(server->visibility_idle);
    server->compositor->x11 = NULL;
    if (server->listener)
        wl_event_source_remove(server->listener);
    xkb_keymap_unref(server->default_keymap);
    x11_atoms_finish(&server->atoms);
    x11_properties_clear(&server->root_properties);
    if (server->abstract_listener)
        wl_event_source_remove(server->abstract_listener);
    if (server->abstract_fd >= 0)
        close(server->abstract_fd);
    if (server->fd >= 0)
        close(server->fd);
    if (server->display >= 0)
        unlink(server->address.sun_path);
    free(server->key_grabs);
    if (server->root_grab_window) {
        struct x11_window *root = server->root_grab_window;
        if (root->content) wlr_scene_node_destroy(&root->content->node);
        if (root->pixels) x12_pixels_unref(root->pixels);
        pixmap_unref(root->background_tile);
        free(root);
    }
    free(server->bridge_owner);
    free(server);
}

static struct x11_property *export_property(struct x11_window *window, const char *name)
{
    uint32_t atom;
    if (!x11_atom_intern(&window->owner->server->atoms, name, strlen(name), true, &atom))
        return NULL;
    return x11_property_find(&window->properties, atom);
}

void x12_x11_export_refresh(struct x12_x11 *server, struct x12_export *bridge)
{
    struct x11_window *window;
    wl_list_for_each(window, &server->windows, link) {
        if (!window->parent && window->mapped && !window->input_only && window->override_redirect)
            continue;
        if (window->parent || !window->mapped || window->input_only || window->wayland) {
            set_window_exported(window, false);
            continue;
        }
        set_window_exported(window, true);
        char title[256] = "X11 window", app_id[256] = "x12-x11";
        struct x11_property *name = export_property(window, "_NET_WM_NAME");
        if (!name) name = export_property(window, "WM_NAME");
        if (name && name->format == 8) snprintf(title, sizeof(title), "%.*s", (int)(name->size < 255 ? name->size : 255), name->value);
        struct x11_property *class = export_property(window, "WM_CLASS");
        if (class && class->format == 8 && class->size) {
            size_t first = strnlen((char *)class->value, class->size);
            if (first + 1 < class->size)
                snprintf(app_id, sizeof(app_id), "%.*s", (int)(class->size - first - 1 < 255 ? class->size - first - 1 : 255), class->value + first + 1);
            else snprintf(app_id, sizeof(app_id), "%.*s", (int)(first < 255 ? first : 255), class->value);
        }
        x12_export_window(bridge, window->id, window->width, window->height, title, app_id, window->export_generation, 0, 0, 0);
    }
    struct x11_window *focused = find_window(server, server->export_focus);
    while (focused && focused->parent)
        focused = focused->parent;
    wl_list_for_each(window, &server->windows, link) {
        if (window->parent || !window->mapped || window->input_only ||
                !window->override_redirect || window->width == 0 || window->height == 0)
            continue;
        struct x11_window *parent = find_window(server, window->export_popup_parent);
        if (window->export_popup_parent && (!parent || !parent->exported)) {
            window_request(window->owner, X_UnmapWindow, window->id);
            continue;
        }
        if (!parent)
            parent = focused;
        if (!parent || parent->owner != window->owner || !parent->exported ||
                parent->override_redirect) {
            parent = NULL;
            struct x11_window *candidate;
            wl_list_for_each_reverse(candidate, &server->roots, sibling) {
                if (candidate->owner == window->owner && candidate->exported &&
                        !candidate->override_redirect) {
                    parent = candidate;
                    break;
                }
            }
        }
        if (!parent) {
            set_window_exported(window, true);
            x12_export_overlay(bridge, window->id, window->width, window->height,
                window->export_generation, window->x + window->border_width,
                window->y + window->border_width, server->keyboard_grab_owner == window->owner);
            continue;
        }
        window->export_popup_parent = parent->id;
        set_window_exported(window, true);
        x12_export_window(bridge, window->id, window->width, window->height,
            NULL, NULL, window->export_generation, parent->id,
            window->x - parent->x + window->border_width - parent->border_width,
            window->y - parent->y + window->border_width - parent->border_width);
    }
    /* MapWindow and GrabPointer may arrive before the first export pass. */
    struct x11_window *grab = server->export_pointer_grab;
    x12_export_confine(bridge, grab && grab->active_grab.confine == grab->id ? grab->id : 0);
}

void x12_x11_export_restore(struct x12_x11 *server)
{
    x12_x11_export_focus(server, 0);
    struct x11_window *window;
    wl_list_for_each(window, &server->windows, link) {
        set_window_exported(window, false);
    }
}

static void export_draw_window(struct x11_window *window, uint32_t *data, int stride,
                               int x, int y, const struct wlr_box *clip)
{
    if (!window->mapped || window->input_only) return;
    struct wlr_box area = {x, y, window->width, window->height}, visible;
    if (!x12_box_intersection(&visible, clip, &area)) return;
    finish_upload(window);
    for (int row = visible.y; row < visible.y + visible.height; ++row) {
        uint32_t *dest = data + (size_t)row * stride;
        if (window->pixels) {
            memcpy(dest + visible.x, window->pixels->data + (size_t)(row - y) * window->width + visible.x - x,
                   (size_t)visible.width * 4);
        } else if (!window->background_none) {
            for (int col = visible.x; col < visible.x + visible.width; ++col)
                dest[col] = window->background_pixel;
        }
    }
    struct x11_window *child;
    wl_list_for_each(child, &window->children, sibling)
        export_draw_window(child, data, stride, x + child->x + child->border_width,
                           y + child->y + child->border_width, &visible);
}

const struct x12_pixels *x12_x11_export_page(struct x12_x11 *server, uint32_t id, int width, int height)
{
    struct x11_window *window = find_window(server, id);
    if (!window || !window->mapped || window->width != width || window->height != height ||
        window->upload_rows || !direct_export(window))
        return NULL;
    return window->pixels;
}

bool x12_x11_export_draw(struct x12_x11 *server, uint32_t id, uint32_t *data, int width, int height)
{
    struct x11_window *window = find_window(server, id);
    if (!window || !window->mapped || width != window->width || height != window->height) return false;
    if (!window->pixels && window->background_none)
        memset(data, 0, (size_t)width * height * 4);
    struct wlr_box clip = {0, 0, width, height};
    export_draw_window(window, data, width, 0, 0, &clip);
    return true;
}

static uint32_t hint_word(const struct x11_property *property, size_t index)
{
    uint32_t word = 0;
    if (property && property->format == 32 && index < property->size / 4)
        memcpy(&word, property->value + index * 4, 4);
    return word;
}

struct x12_window_hints x12_x11_export_hints(struct x12_x11 *server, uint32_t id)
{
    struct x12_window_hints hints = {0};
    struct x11_window *window = find_window(server, id);
    if (!window) return hints;
    x12_x11_export_min_size(server, id, &hints.min_width, &hints.min_height);
    struct x11_property *size = export_property(window, "WM_NORMAL_HINTS");
    if (size && size->type == XA_WM_SIZE_HINTS && (hint_word(size, 0) & (1u << 5))) {
        uint32_t w = hint_word(size, 7), h = hint_word(size, 8);
        if (w <= UINT16_MAX && (int)w >= hints.min_width) hints.max_width = w;
        if (h <= UINT16_MAX && (int)h >= hints.min_height) hints.max_height = h;
    }
    struct x11_property *motif = export_property(window, "_MOTIF_WM_HINTS");
    hints.undecorated = (motif && motif->size >= 12 && (hint_word(motif, 0) & 2) &&
                         !hint_word(motif, 2)) || export_property(window, "_GTK_FRAME_EXTENTS");
    uint32_t transient = hint_word(export_property(window, "WM_TRANSIENT_FOR"), 0);
    if (transient && transient != X11_ROOT && transient != id) hints.parent = transient;
    uint32_t type = hint_word(export_property(window, "_NET_WM_WINDOW_TYPE"), 0);
    size_t length;
    const char *name = type ? x11_atom_name(&server->atoms, type, &length) : NULL;
    bool dialog = name && (!strcmp(name, "_NET_WM_WINDOW_TYPE_DIALOG") ||
                           !strcmp(name, "_NET_WM_WINDOW_TYPE_UTILITY") ||
                           !strcmp(name, "_NET_WM_WINDOW_TYPE_SPLASH"));
    struct x11_property *state = export_property(window, "_NET_WM_STATE");
    if (state && state->type == XA_ATOM && state->format == 32) {
        uint32_t fullscreen = server_atom(server, "_NET_WM_STATE_FULLSCREEN");
        for (size_t i = 0; i < state->size / 4; ++i)
            if (hint_word(state, i) == fullscreen) { hints.fullscreen = true; break; }
    }
    hints.floating = dialog || transient || hints.undecorated;
    return hints;
}

void x12_x11_export_min_size(struct x12_x11 *server, uint32_t id, int *width, int *height)
{
    *width = *height = 0;
    struct x11_window *window = find_window(server, id);
    struct x11_property *hints = window ? export_property(window, "WM_NORMAL_HINTS") : NULL;
    if (!hints || hints->format != 32 || hints->type != 41 /* WM_SIZE_HINTS */ ||
            hints->size < 7 * sizeof(uint32_t))
        return;
    uint32_t flags;
    int32_t minimum[2];
    memcpy(&flags, hints->value, sizeof(flags));
    if (!(flags & (1u << 4))) // PMinSize
        return;
    memcpy(minimum, hints->value + 5 * sizeof(uint32_t), sizeof(minimum));
    if (minimum[0] > 0 && minimum[0] <= UINT16_MAX)
        *width = minimum[0];
    if (minimum[1] > 0 && minimum[1] <= UINT16_MAX)
        *height = minimum[1];
}

void x12_x11_export_resize(struct x12_x11 *server, uint32_t id, int width, int height)
{
    struct x11_window *window = find_window(server, id);
    if (!window || !window->exported || width <= 0 || height <= 0 || width > UINT16_MAX || height > UINT16_MAX ||
        (uint64_t)width * height > X11_MAX_BACKING_PIXELS || (width == window->width && height == window->height)) return;
    struct wlr_box preserved = {0};
    if (!resize_window_pixels(window, width, height, 0, 0, &preserved)) return;
    resize_children(window, 0, 0, width - window->width, height - window->height);
    window->width = width; window->height = height;
    clip_window_scene(window, true);
    structure_event(window, ConfigureNotify);
    expose_window_damage(window, window->bit_gravity == ForgetGravity ? NULL : &preserved);
}

void x12_x11_export_focus(struct x12_x11 *server, uint32_t id)
{
    /* Sway may send the activating key's release to another surface. */
    if (!id && server->keyboard_passive_grab)
        release_keyboard_grab(server);
    if (server->export_focus == id) return;
    struct x11_window *old = find_window(server, server->export_focus), *next = find_window(server, id);
    if (old) window_activate(&old->view, false);
    server->export_focus = next ? id : 0;
    if (next) window_activate(&next->view, true);
    x12_export_schedule(server->export);
}

void x12_x11_export_dismiss(struct x12_x11 *server, uint32_t id)
{
    struct x11_window *window = find_window(server, id);
    if (window && window->override_redirect)
        window_request(window->owner, X_UnmapWindow, id);
}

void x12_x11_export_close(struct x12_x11 *server, uint32_t id)
{
    struct x11_window *window = find_window(server, id);
    if (!window) return;
    uint32_t protocol, delete;
    if (x11_atom_intern(&server->atoms, "WM_PROTOCOLS", 12, true, &protocol) &&
        x11_atom_intern(&server->atoms, "WM_DELETE_WINDOW", 16, true, &delete)) {
        struct x11_property *property = x11_property_find(&window->properties, protocol);
        if (property && property->format == 32) {
            for (size_t offset = 0; offset + 4 <= property->size; offset += 4) {
                uint32_t atom; memcpy(&atom, property->value + offset, 4);
                if (atom == delete) {
                    uint8_t *event = queue_event(window->owner, ClientMessage | 128);
                    if (event) {
                        event[1] = 32; put32(window->owner, event + 4, id);
                        put32(window->owner, event + 8, protocol); put32(window->owner, event + 12, delete);
                        put32(window->owner, event + 16, monotonic_ms());
                    }
                    return;
                }
            }
        }
    }
    client_destroy(window->owner);
}

static struct x11_window *export_hit(struct x11_window *window, double x, double y)
{
    struct x11_window *child;
    wl_list_for_each_reverse(child, &window->children, sibling) {
        double cx = x - child->x - child->border_width, cy = y - child->y - child->border_width;
        if (child->mapped && cx >= 0 && cy >= 0 && cx < child->width && cy < child->height)
            return export_hit(child, cx, cy);
    }
    return window;
}

void x12_x11_export_input(struct x12_x11 *server, uint32_t id, enum x12_input_kind kind, uint32_t time,
                          uint32_t code, bool pressed, double x, double y, uint32_t mods, unsigned buttons)
{
    struct x11_window *root = find_window(server, id);
    if (!root || !root->exported) return;
    struct x11_window *target = kind == X12_KEYBOARD_KEY ? find_window(server, server->export_focus) : export_hit(root, x, y);
    if (!target) target = root;
    int rx = 0, ry = 0;
    window_origin(root, &rx, &ry);
    struct x12_input_event event = {.kind = kind, .time = time ? time : monotonic_ms(), .code = code, .pressed = pressed,
        .modifiers = mods, .forwarded = true, .root_x = rx + x, .root_y = ry + y, .buttons = buttons};
    if (kind == X12_POINTER_MOTION || kind == X12_POINTER_ENTER || kind == X12_POINTER_LEAVE) {
        if (kind != X12_POINTER_LEAVE) {
            // Retain the surface origin in compositor coordinates after wl_pointer.leave.
            root->export_pointer_offset_x = event.root_x - server->compositor->cursor.x;
            root->export_pointer_offset_y = event.root_y - server->compositor->cursor.y;
            root->export_pointer_offset_valid = true;
        }
        server->export_pointer_x = event.root_x;
        server->export_pointer_y = event.root_y;
        struct x11_window *previous = find_window(server, server->export_hover);
        if (kind == X12_POINTER_LEAVE || previous != target) {
            if (previous) { event.kind = X12_POINTER_LEAVE; window_input(&previous->view, &event); }
            server->export_hover = 0;
            if (kind == X12_POINTER_LEAVE) return;
            event.kind = X12_POINTER_ENTER; window_input(&target->view, &event);
            server->export_hover = target->id;
        }
        if (kind == X12_POINTER_ENTER) return;
        event.kind = X12_POINTER_MOTION;
    }
    window_input(&target->view, &event);
}
