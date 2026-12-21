#define _GNU_SOURCE
#include "server.h"
#include "atoms.h"
#include "properties.h"
#include "../core/window.h"
#include "../core/pixels.h"

#include <X11/X.h>
#include <X11/Xproto.h>
#include <errno.h>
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
#include <wlr/types/wlr_cursor.h>
#include <wlr/util/box.h>

enum {
    X11_ROOT = 0x100,
    X11_COLORMAP = 0x101,
    X11_VISUAL = 0x102,
    X11_WIDTH = 1024,
    X11_HEIGHT = 768,
    X11_MAX_REQUEST = 65535 * 4,
    X11_MAX_CLIENTS = 16,
    X11_MAX_GCS = 32,
    X11_MAX_WINDOWS = 64,
    X11_MAX_BACKING_PIXELS = 8 * 1024 * 1024,
    X11_MAX_DRAW_PIXELS = 16 * 1024 * 1024,
    X11_ID_MASK = 0x000fffff,
};

struct x12_x11 {
    struct wl_event_loop *loop;
    struct wl_event_source *listener, *abstract_listener;
    struct wl_list clients, windows, root_properties;
    struct x11_atoms atoms;
    struct x12_server *compositor;
    unsigned window_count;
    size_t backing_pixels;
    unsigned client_count;
    uint32_t slots;
    int fd, abstract_fd, display;
    struct sockaddr_un address;
};

struct x11_window {
    struct x12_window view;
    struct x11_client *owner;
    struct wl_list link, properties;
    struct wlr_scene_rect *background;
    struct wlr_scene_buffer *content;
    struct x12_pixels *pixels;
    uint32_t id, events, background_pixel;
    int16_t x, y;
    uint16_t width, height;
    bool mapped, override_redirect;
};

struct x11_gc {
    uint32_t id, foreground, background;
};

struct x11_client {
    struct x12_x11 *server;
    struct wl_event_source *source;
    struct wl_list link;
    int fd;
    unsigned slot;
    bool established, big_endian, closing;
    uint16_t sequence;
    struct x11_gc graphics_contexts[X11_MAX_GCS];
    size_t input_size, output_size, output_sent;
    uint8_t input[X11_MAX_REQUEST];
    uint8_t output[4096];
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

static void window_destroy(struct x11_window *window)
{
    x12_window_hide(&window->view);
    if (window->pixels) {
        window->owner->server->backing_pixels -= (size_t)window->width * window->height;
        wlr_buffer_drop(&window->pixels->buffer);
    }
    wlr_scene_node_destroy(&window->view.tree->node);
    x11_properties_clear(&window->properties);
    wl_list_remove(&window->link);
    window->owner->server->window_count--;
    free(window);
}

static void client_destroy(struct x11_client *client)
{
    struct x11_window *window, *next;
    wl_list_for_each_safe(window, next, &client->server->windows, link) {
        if (window->owner == client)
            window_destroy(window);
    }
    client->server->slots &= ~(UINT32_C(1) << client->slot);
    client->server->client_count--;
    wl_list_remove(&client->link);
    wl_event_source_remove(client->source);
    close(client->fd);
    free(client);
}

static void setup_reply(struct x11_client *client)
{
    /* Success prefix, server descriptor, vendor, format, screen, depth, visual. */
    uint8_t *out = client->output;
    client->output_size = 124;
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
    setup[21] = 1;
    setup[24] = 32;
    setup[25] = 32;
    setup[26] = 8;
    setup[27] = 255;
    memcpy(setup + 32, "X12", 3);

    uint8_t *format = setup + 36;
    format[0] = 24;
    format[1] = 32;
    format[2] = 32;

    uint8_t *screen = format + 8;
    put32(client, screen, X11_ROOT);
    put32(client, screen + 4, X11_COLORMAP);
    put32(client, screen + 8, 0xffffff);
    put16(client, screen + 20, X11_WIDTH);
    put16(client, screen + 22, X11_HEIGHT);
    put16(client, screen + 24, 271);
    put16(client, screen + 26, 203);
    put16(client, screen + 28, 1);
    put16(client, screen + 30, 1);
    put32(client, screen + 32, X11_VISUAL);
    screen[38] = 24;
    screen[39] = 1;

    uint8_t *depth = screen + 40;
    depth[0] = 24;
    put16(client, depth + 2, 1);
    uint8_t *visual = depth + 8;
    put32(client, visual, X11_VISUAL);
    visual[4] = TrueColor;
    visual[5] = 8;
    put16(client, visual + 6, 256);
    put32(client, visual + 8, 0xff0000);
    put32(client, visual + 12, 0x00ff00);
    put32(client, visual + 16, 0x0000ff);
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

static bool resource_id_available(struct x11_client *client, uint32_t id)
{
    return (id & ~(uint32_t)X11_ID_MASK) == (client->slot + 1) << 20 &&
        !find_window(client->server, id) && !find_gc(client, id);
}

static void pixel_color(uint32_t pixel, float color[4])
{
    color[0] = ((pixel >> 16) & 255) / 255.0f;
    color[1] = ((pixel >> 8) & 255) / 255.0f;
    color[2] = (pixel & 255) / 255.0f;
    color[3] = 1.0f;
}

static uint8_t *queue_event(struct x11_client *client, uint8_t type)
{
    if (client->closing)
        return NULL;
    if (sizeof(client->output) - client->output_size < 32 && client->output_sent) {
        size_t pending = client->output_size - client->output_sent;
        memmove(client->output, client->output + client->output_sent, pending);
        client->output_size = pending;
        client->output_sent = 0;
    }
    if (sizeof(client->output) - client->output_size < 32) {
        if (type != MotionNotify)
            client->closing = true;
        return NULL;
    }
    uint8_t *out = client->output + client->output_size;
    client->output_size += 32;
    memset(out, 0, 32);
    out[0] = type;
    put16(client, out + 2, client->sequence);
    wl_event_source_fd_update(client->source, WL_EVENT_WRITABLE);
    return out;
}

static void window_activate(struct x12_window *view, bool active)
{
    struct x11_window *window = wl_container_of(view, window, view);
    if (window->events & FocusChangeMask) {
        uint8_t *out = queue_event(window->owner, active ? FocusIn : FocusOut);
        if (out) {
            out[1] = NotifyNonlinear;
            put32(window->owner, out + 4, window->id);
            out[8] = NotifyNormal;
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

static void window_input(struct x12_window *view, const struct x12_input_event *event)
{
    struct x11_window *window = wl_container_of(view, window, view);
    struct x11_client *client = window->owner;
    unsigned buttons = view->server->pointer_grab_buttons;
    uint16_t state = event->modifiers;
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
    if (!(window->events & mask))
        return;

    uint8_t *out = queue_event(client, type);
    if (!out)
        return;
    double x = view->server->cursor->x, y = view->server->cursor->y;
    out[1] = detail;
    put32(client, out + 4, event->time);
    put32(client, out + 8, X11_ROOT);
    put32(client, out + 12, window->id);
    put16(client, out + 20, (uint16_t)event_coordinate(x));
    put16(client, out + 22, (uint16_t)event_coordinate(y));
    put16(client, out + 24, (uint16_t)event_coordinate(x - window->x));
    put16(client, out + 26, (uint16_t)event_coordinate(y - window->y));
    put16(client, out + 28, state);
    out[30] = 1;
}

static void create_window(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    const uint32_t supported = CWBackPixel | CWBorderPixel | CWOverrideRedirect |
                               CWEventMask | CWColormap;
    uint32_t id = get32(client, in + 4);
    uint32_t parent = get32(client, in + 8);
    uint16_t width = get16(client, in + 16), height = get16(client, in + 18);
    uint16_t class = get16(client, in + 22);
    uint32_t visual = get32(client, in + 24);
    uint32_t mask = get32(client, in + 28);
    if (!resource_id_available(client, id)) {
        request_error(client, X_CreateWindow, BadIDChoice, id);
        return;
    }
    if (parent != X11_ROOT) {
        request_error(client, X_CreateWindow,
            find_window(client->server, parent) ? BadImplementation : BadWindow, parent);
        return;
    }
    if (!width || !height) {
        request_error(client, X_CreateWindow, BadValue, 0);
        return;
    }
    if ((in[1] && in[1] != 24) || (class && class != InputOutput) ||
        (visual && visual != X11_VISUAL) || get16(client, in + 20) != 0 ||
        (mask & ~supported)) {
        request_error(client, X_CreateWindow, BadImplementation, 0);
        return;
    }

    uint32_t background = 0, events = 0;
    bool override = false;
    size_t offset = 32;
    for (uint32_t bits = mask; bits; bits &= bits - 1) {
        if (offset + 4 > size) {
            request_error(client, X_CreateWindow, BadLength, 0);
            return;
        }
        uint32_t bit = bits & (0u - bits);
        uint32_t value = get32(client, in + offset);
        if (bit == CWBackPixel)
            background = value;
        else if (bit == CWEventMask)
            events = value;
        else if (bit == CWOverrideRedirect)
            override = value != 0;
        else if (bit == CWColormap && value && value != X11_COLORMAP) {
            request_error(client, X_CreateWindow, BadColor, value);
            return;
        }
        offset += 4;
    }
    if (offset != size) {
        request_error(client, X_CreateWindow, BadLength, 0);
        return;
    }
    if (client->server->window_count == X11_MAX_WINDOWS) {
        request_error(client, X_CreateWindow, BadAlloc, 0);
        return;
    }

    struct x11_window *window = calloc(1, sizeof(*window));
    if (!window || !x12_window_init(&window->view, client->server->compositor, NULL)) {
        free(window);
        request_error(client, X_CreateWindow, BadAlloc, 0);
        return;
    }
    float color[4];
    pixel_color(background, color);
    window->background = wlr_scene_rect_create(window->view.tree, width, height, color);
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
    window->events = events;
    window->background_pixel = background;
    window->override_redirect = override;
    window->view.focusable = !override;
    window->view.activate = window_activate;
    window->view.input = window_input;
    wlr_scene_node_set_position(&window->view.tree->node, window->x, window->y);
    wl_list_init(&window->properties);
    wl_list_insert(client->server->windows.prev, &window->link);
    client->server->window_count++;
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
    if (window->owner != client) {
        request_error(client, opcode, BadAccess, id);
        return;
    }

    if (opcode == X_DestroyWindow) {
        window_destroy(window);
    } else if (opcode == X_UnmapWindow) {
        window->mapped = false;
        x12_window_hide(&window->view);
    } else if (!window->mapped) {
        window->mapped = true;
        wlr_scene_node_set_enabled(&window->view.tree->node, true);
        if (window->events & ExposureMask) {
            uint8_t *out = packet(client, Expose);
            put32(client, out + 4, id);
            put16(client, out + 12, window->width);
            put16(client, out + 14, window->height);
        }
    }
}

static void create_gc(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4);
    uint32_t drawable = get32(client, in + 8);
    uint32_t mask = get32(client, in + 12);
    if (mask & ~((UINT32_C(1) << (GCLastBit + 1)) - 1)) {
        request_error(client, X_CreateGC, BadValue, mask);
        return;
    }
    unsigned values = 0;
    for (uint32_t bits = mask; bits; bits &= bits - 1)
        values++;
    if (size != 16 + 4 * values) {
        request_error(client, X_CreateGC, BadLength, 0);
        return;
    }
    if (drawable != X11_ROOT && !find_window(client->server, drawable)) {
        request_error(client, X_CreateGC, BadDrawable, drawable);
        return;
    }
    if (!resource_id_available(client, id)) {
        request_error(client, X_CreateGC, BadIDChoice, id);
        return;
    }

    struct x11_gc *empty = NULL;
    for (size_t i = 0; i < X11_MAX_GCS; ++i) {
        struct x11_gc *gc = &client->graphics_contexts[i];
        if (!gc->id && !empty)
            empty = gc;
    }
    if (!empty) {
        request_error(client, X_CreateGC, BadAlloc, 0);
        return;
    }
    if (mask & ~(GCForeground | GCBackground)) {
        request_error(client, X_CreateGC, BadImplementation, 0);
        return;
    }
    *empty = (struct x11_gc){.id = id, .background = 1};
    const uint8_t *value = in + 16;
    if (mask & GCForeground) {
        empty->foreground = get32(client, value);
        value += 4;
    }
    if (mask & GCBackground)
        empty->background = get32(client, value);
}

static void free_gc(struct x11_client *client, uint32_t id)
{
    for (size_t i = 0; id && i < X11_MAX_GCS; ++i) {
        if (client->graphics_contexts[i].id == id) {
            client->graphics_contexts[i].id = 0;
            return;
        }
    }
    request_error(client, X_FreeGC, BadGC, id);
}

static struct x12_pixels *copy_window_pixels(struct x11_window *window)
{
    size_t count = (size_t)window->width * window->height;
    if (!window->pixels &&
        count > X11_MAX_BACKING_PIXELS - window->owner->server->backing_pixels)
        return NULL;

    struct x12_pixels *pixels = x12_pixels_create(window->width, window->height);
    if (!pixels)
        return NULL;
    if (window->pixels) {
        memcpy(pixels->data, window->pixels->data, count * sizeof(*pixels->data));
    } else {
        for (size_t i = 0; i < count; ++i)
            pixels->data[i] = window->background_pixel;
    }
    return pixels;
}

static bool publish_pixels(struct x11_window *window, struct x12_pixels *pixels)
{
    if (!window->content) {
        window->content = wlr_scene_buffer_create(window->view.tree, &pixels->buffer);
        if (!window->content)
            return false;
        window->owner->server->backing_pixels += (size_t)window->width * window->height;
    } else {
        wlr_scene_buffer_set_buffer(window->content, &pixels->buffer);
        wlr_buffer_drop(&window->pixels->buffer);
    }
    window->pixels = pixels;
    return true;
}

static struct wlr_box clipped_rectangle(struct x11_window *window, int x, int y,
                                        unsigned width, unsigned height)
{
    struct wlr_box bounds = {.width = window->width, .height = window->height};
    struct wlr_box requested = {.x = x, .y = y, .width = width, .height = height};
    struct wlr_box clipped;
    if (!wlr_box_intersection(&clipped, &bounds, &requested))
        return (struct wlr_box){0};
    return clipped;
}

static void fill_rectangles(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t drawable = get32(client, in + 4);
    uint32_t gc_id = get32(client, in + 8);
    struct x11_window *window = find_window(client->server, drawable);
    struct x11_gc *gc = find_gc(client, gc_id);
    if (!window || !gc) {
        request_error(client, X_PolyFillRectangle, window ? BadGC : BadDrawable,
                      window ? gc_id : drawable);
        return;
    }
    if (size == 12)
        return;

    struct x12_pixels *pixels = copy_window_pixels(window);
    if (!pixels) {
        request_error(client, X_PolyFillRectangle, BadAlloc, 0);
        return;
    }
    size_t remaining = X11_MAX_DRAW_PIXELS;
    for (size_t offset = 12; offset < size; offset += 8) {
        struct wlr_box rect = clipped_rectangle(window,
            (int16_t)get16(client, in + offset), (int16_t)get16(client, in + offset + 2),
            get16(client, in + offset + 4), get16(client, in + offset + 6));
        size_t area = (size_t)rect.width * rect.height;
        if (area > remaining) {
            wlr_buffer_drop(&pixels->buffer);
            request_error(client, X_PolyFillRectangle, BadAlloc, 0);
            return;
        }
        remaining -= area;
        for (int y = rect.y; y < rect.y + rect.height; ++y) {
            uint32_t *row = pixels->data + (size_t)y * window->width + rect.x;
            for (int x = 0; x < rect.width; ++x)
                row[x] = gc->foreground;
        }
    }

    if (!publish_pixels(window, pixels)) {
        wlr_buffer_drop(&pixels->buffer);
        request_error(client, X_PolyFillRectangle, BadAlloc, 0);
    }
}

static void put_image(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t drawable = get32(client, in + 4), gc_id = get32(client, in + 8);
    struct x11_window *window = find_window(client->server, drawable);
    if (!window || !find_gc(client, gc_id)) {
        request_error(client, X_PutImage, window ? BadGC : BadDrawable,
                      window ? gc_id : drawable);
        return;
    }
    if (in[1] != ZPixmap || in[20] != 0 || in[21] != 24) {
        request_error(client, X_PutImage, BadMatch, drawable);
        return;
    }
    unsigned width = get16(client, in + 12), height = get16(client, in + 14);
    if (!width || !height || (size - 24) / 4 != (uint64_t)width * height) {
        request_error(client, X_PutImage, BadLength, 0);
        return;
    }
    int x = (int16_t)get16(client, in + 16), y = (int16_t)get16(client, in + 18);
    struct wlr_box rect = clipped_rectangle(window, x, y, width, height);
    if (!rect.width || !rect.height)
        return;

    struct x12_pixels *pixels = copy_window_pixels(window);
    if (!pixels) {
        request_error(client, X_PutImage, BadAlloc, 0);
        return;
    }
    for (int row = rect.y; row < rect.y + rect.height; ++row) {
        const uint8_t *src = in + 24 + 4 * ((size_t)(row - y) * width + (rect.x - x));
        uint32_t *dst = pixels->data + (size_t)row * window->width + rect.x;
        /* Image bytes use the server's advertised order, independent of request order. */
        for (int col = 0; col < rect.width; ++col, src += 4)
            dst[col] = (uint32_t)src[2] << 16 | (uint32_t)src[1] << 8 | src[0];
    }
    if (!publish_pixels(window, pixels)) {
        wlr_buffer_drop(&pixels->buffer);
        request_error(client, X_PutImage, BadAlloc, 0);
    }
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

static void property_notify(struct x11_window *window, uint32_t atom, uint8_t state)
{
    if (!window || !(window->events & PropertyChangeMask))
        return;
    struct x11_client *owner = window->owner;
    uint8_t *out = queue_event(owner, PropertyNotify);
    if (!out)
        return;
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    put32(owner, out + 4, window->id);
    put32(owner, out + 8, atom);
    put32(owner, out + 12, (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
    out[16] = state;
}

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
            property_notify(window, atom, PropertyDelete);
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
        uint8_t value[X11_MAX_PROPERTY_BYTES];
        if (bytes > sizeof(value)) {
            request_error(client, opcode, BadAlloc, 0);
            return;
        }
        x11_property_copy(value, in + 24, bytes, format, client->big_endian);
        int error = x11_property_change(properties, atom, type, format, mode, value, bytes);
        if (error != Success)
            request_error(client, opcode, error, 0);
        else
            property_notify(window, atom, PropertyNewValue);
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
        property_notify(window, atom, PropertyDelete);
    }
}

static void request(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint8_t opcode = in[0];
    client->sequence++;

    switch (opcode) {
    case X_NoOperation:
        return;
    case X_GetInputFocus:
        if (size == 4) {
            struct x12_window *focused = client->server->compositor->focused;
            uint8_t *out = packet(client, 1);
            if (focused && focused->input == window_input) {
                struct x11_window *window = wl_container_of(focused, window, view);
                put32(client, out + 8, window->id);
            }
            return;
        }
        break;
    case X_ListExtensions:
        if (size == 4) {
            packet(client, 1);
            return;
        }
        break;
    case X_QueryExtension:
        if (size >= 8 && size == 8 + padded(get16(client, in + 4))) {
            packet(client, 1);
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
    case X_MapWindow:
    case X_UnmapWindow:
    case X_DestroyWindow:
        if (size == 8) {
            window_request(client, opcode, get32(client, in + 4));
            return;
        }
        break;
    case X_PolyFillRectangle:
        if (size >= 12 && (size - 12) % 8 == 0) {
            fill_rectangles(client, size);
            return;
        }
        break;
    case X_PutImage:
        if (size >= 24) {
            put_image(client, size);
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
            if (id != X11_ROOT && !window) {
                request_error(client, opcode,
                              opcode == X_GetGeometry ? BadDrawable : BadWindow, id);
                return;
            }
            uint8_t *out = packet(client, 1);
            if (opcode == X_GetWindowAttributes) {
                client->output_size = 44;
                memset(out + 32, 0, 12);
                put32(client, out + 4, 3);
                put32(client, out + 8, X11_VISUAL);
                put16(client, out + 12, InputOutput);
                put32(client, out + 16, UINT32_MAX);
                out[25] = 1;
                out[26] = !window || window->mapped ? IsViewable : IsUnmapped;
                out[27] = window && window->override_redirect;
                put32(client, out + 28, X11_COLORMAP);
                if (window) {
                    put32(client, out + 32, window->events);
                    if (window->owner == client)
                        put32(client, out + 36, window->events);
                }
            } else if (opcode == X_GetGeometry) {
                put32(client, out + 8, X11_ROOT);
                out[1] = 24;
                if (window) {
                    put16(client, out + 12, (uint16_t)window->x);
                    put16(client, out + 14, (uint16_t)window->y);
                }
                put16(client, out + 16, window ? window->width : X11_WIDTH);
                put16(client, out + 18, window ? window->height : X11_HEIGHT);
            } else if (opcode == X_QueryTree) {
                put32(client, out + 8, X11_ROOT);
                if (window) {
                    put32(client, out + 12, X11_ROOT);
                } else {
                    put32(client, out + 4, client->server->window_count);
                    put16(client, out + 16, client->server->window_count);
                    struct wlr_scene_node *node;
                    wl_list_for_each(node, &client->server->compositor->scene->tree.children, link) {
                        struct x12_window *view = node->data;
                        if (view && view->input == window_input) {
                            struct x11_window *child = wl_container_of(view, child, view);
                            put32(client, out + client->output_size, child->id);
                            client->output_size += 4;
                        }
                    }
                }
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
    while (client->input_size < size) {
        ssize_t count = recv(client->fd, client->input + client->input_size,
                             size - client->input_size, 0);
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
    return 1;
}

static int read_message(struct x11_client *client)
{
    const uint8_t *in = client->input;
    int result = read_until(client, client->established ? 4 : 12);
    if (result <= 0)
        return result;

    size_t size;
    if (client->established) {
        size = (size_t)get16(client, in + 2) * 4;
        if (size == 0) {
            client->sequence++;
            request_error(client, in[0], BadLength, 0);
            client->closing = true;
            return 1;
        }
    } else {
        if (in[0] != 'B' && in[0] != 'l')
            return -1;
        client->big_endian = in[0] == 'B';
        size = 12 + padded(get16(client, in + 6)) + padded(get16(client, in + 8));
    }
    result = read_until(client, size);
    if (result <= 0)
        return result;

    if (client->established) {
        request(client, size);
    } else if (get16(client, in + 2) == 11 && get16(client, in + 4) == 0) {
        client->established = true;
        setup_reply(client);
    } else {
        setup_failure(client);
    }
    client->input_size = 0;
    return 1;
}

static int client_ready(int fd, uint32_t mask, void *data)
{
    struct x11_client *client = data;
    if (mask & WL_EVENT_ERROR)
        goto disconnect;

    for (unsigned processed = 0; processed < 32; ++processed) {
        while (client->output_sent < client->output_size) {
            ssize_t count = send(fd, client->output + client->output_sent,
                                 client->output_size - client->output_sent,
                                 MSG_NOSIGNAL);
            if (count > 0) {
                client->output_sent += (size_t)count;
            } else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                wl_event_source_fd_update(client->source, WL_EVENT_WRITABLE);
                return 0;
            } else if (count == 0 || errno != EINTR) {
                goto disconnect;
            }
        }
        client->output_sent = client->output_size = 0;
        if (client->closing)
            goto disconnect;
        int result = read_message(client);
        if (result < 0 || (result == 0 && (mask & WL_EVENT_HANGUP)))
            goto disconnect;
        if (result == 0)
            break;
    }
    wl_event_source_fd_update(client->source,
        client->output_size ? WL_EVENT_WRITABLE : WL_EVENT_READABLE);
    return 0;

disconnect:
    client_destroy(client);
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
        if (server->client_count == X11_MAX_CLIENTS ||
            getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) < 0 ||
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
        while (server->slots & (UINT32_C(1) << client->slot))
            client->slot++;
        client->source = wl_event_loop_add_fd(server->loop, client_fd,
                                              WL_EVENT_READABLE, client_ready, client);
        if (!client->source) {
            close(client_fd);
            free(client);
            continue;
        }
        server->slots |= UINT32_C(1) << client->slot;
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
    server->fd = server->abstract_fd = -1;
    server->display = -1;
    wl_list_init(&server->clients);
    wl_list_init(&server->windows);
    wl_list_init(&server->root_properties);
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
    if (!server->listener || !server->abstract_listener)
        goto fail;
    return server;

fail:
    x12_x11_destroy(server);
    return NULL;
}

int x12_x11_display_number(const struct x12_x11 *server)
{
    return server->display;
}

void x12_x11_destroy(struct x12_x11 *server)
{
    if (!server)
        return;
    struct x11_client *client, *next;
    wl_list_for_each_safe(client, next, &server->clients, link)
        client_destroy(client);
    if (server->listener)
        wl_event_source_remove(server->listener);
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
    free(server);
}
