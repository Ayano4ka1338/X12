#include "../output/frame.h"
#include "../core/geometry.h"
#include "cursor.h"
#include "../output/scene.h"
#include "theme.h"
#include "../wayland/viewport.h"
#include "../server/server.h"
#include "../core/pixels.h"
#include "../core/format.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/edges.h>
#include <wlr/render/wlr_texture.h>

/* Keep fractional logical coordinates until the output presents the pointer.
 * Project gaps onto the nearest monitor, not the layout bounding rectangle. */
static bool position(struct x12_server *server, double x, double y)
{
    if (!x12_layout_project(&server->layout, &x, &y)) return false;
    server->cursor.x = x;
    server->cursor.y = y;
    return true;
}

bool x12_cursor_absolute(struct x12_server *server, struct wlr_pointer *pointer,
                         double nx, double ny, double *x, double *y)
{
    struct wlr_output *output = NULL;
    if (pointer->output_name) {
        struct x12_monitor *entry;
        wl_list_for_each(entry, &server->layout.outputs, link) {
            if (!strcmp(entry->output->name, pointer->output_name)) {
                output = entry->output;
                break;
            }
        }
    }
    struct wlr_box box;
    x12_layout_box(&server->layout, output, &box);
    if (x12_box_empty(&box)) return false;
    /* A device mapped to an output must stay there at the inclusive
     * upper limit, even if a neighbouring output starts at that edge. */
    if (output && nx >= 1) nx = (box.width - 1.0) / box.width;
    if (output && ny >= 1) ny = (box.height - 1.0) / box.height;
    *x = isnan(nx) ? server->cursor.x : box.x + nx * box.width;
    *y = isnan(ny) ? server->cursor.y : box.y + ny * box.height;
    return isfinite(*x) && isfinite(*y);
}

/* Snapshot only the requested cursor image while the client buffer is
 * accessible. The sprite must not retain a pointer into a shared pool. */
static struct x12_pixels *sample_image(const void *src, size_t stride, uint32_t code,
        int sw, int sh, const struct wlr_fbox *box, enum wl_output_transform transform,
        int w, int h)
{
    struct x12_format format = x12_format(code);
    if (!format.bytes || stride / format.bytes < (size_t)sw) return NULL;
    struct x12_pixels *dst = x12_pixels_create(w, h);
    if (!dst) return NULL;
    dst->format = DRM_FORMAT_ARGB8888;
    struct x12_axes axes = x12_buffer_axes(transform);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            double u = (x + .5) / w, v = (y + .5) / h;
            double a = axes.swap ? v : u, b = axes.swap ? u : v;
            if (axes.reverse_x) a = 1 - a;
            if (axes.reverse_y) b = 1 - b;
            int sx = box->x + a * box->width, sy = box->y + b * box->height;
            if (sx >= 0 && sx < sw && sy >= 0 && sy < sh) {
                const uint8_t *row = (const uint8_t *)src + (size_t)sy * stride;
                dst->data[(size_t)y * w + x] = x12_read_pixel(row + (size_t)sx * format.bytes, format);
            }
        }
    }
    return dst;
}

static struct x12_pixels *surface_image(struct wlr_surface *surface, int w, int h)
{
    struct wlr_buffer *buffer = surface->buffer->source;
    struct wlr_fbox box;
    x12_viewport_source(&surface->current, &box);
    enum wl_output_transform transform = surface->current.transform;
    struct wlr_shm_attributes shm;
    struct x12_pixel_map map;
    if (x12_pixels_shm(buffer, &shm) && x12_pixels_read(buffer, &map)) {
        struct x12_pixels *image = sample_image(map.data, map.stride, map.format,
            buffer->width, buffer->height, &box, transform, w, h);
        x12_pixels_end(buffer);
        if (image) return image;
    }

    /* GPU-only buffers and released sources may have just a texture. */
    struct wlr_texture *texture = surface->buffer->texture;
    if (!texture || (uint64_t)texture->width * texture->height > 4096 * 4096) return NULL;
    struct x12_pixels *raw = x12_pixels_create(texture->width, texture->height);
    if (!raw) return NULL;
    raw->format = DRM_FORMAT_ARGB8888;
    size_t stride = (size_t)texture->width * 4;
    struct x12_pixels *image = NULL;
    if (wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options){
            .data = raw->data, .format = raw->format, .stride = stride})) {
        if (!surface->current.viewport.has_src && !transform &&
            w == raw->buffer.width && h == raw->buffer.height) return raw;
        image = sample_image(raw->data, stride, raw->format, raw->buffer.width,
                             raw->buffer.height, &box, transform, w, h);
    }
    x12_pixels_unref(raw);
    return image;
}

/* The image and its hotspot share a pixel grid. Round both once, keeping
 * fractional pointer coordinates separate from the image offset. */
static bool scaled_hotspot(const struct x12_cursor *c, double scale, int *x, int *y)
{
    double hx = c->hotspot_x * scale, hy = c->hotspot_y * scale;
    if (hx < INT32_MIN / 2 || hx > INT32_MAX / 2 || hy < INT32_MIN / 2 || hy > INT32_MAX / 2)
        return false;
    *x = hx + (hx < 0 ? -.5 : .5);
    *y = hy + (hy < 0 ? -.5 : .5);
    return true;
}

static void output_image(struct x12_sprite *sprite)
{
    struct x12_server *server = sprite->server;
    struct wlr_output_cursor *out = sprite->backend;
    struct x12_cursor *c = &server->cursor;
    struct wlr_surface *surface = server->cursor_surface;
    struct wlr_buffer *buffer = c->image ? &c->image->buffer : NULL;
    struct x12_pixels *scaled = NULL;
    double scale = sprite->scene->output->scale;
    if (surface && surface->buffer) {
        const struct wlr_surface_state *state = &surface->current;
        buffer = surface->buffer->source;
        double width = state->width * scale, height = state->height * scale;
        if (!out || !buffer || state->viewport.has_src || state->transform ||
            width != buffer->width || height != buffer->height) {
            /* Bound allocations for untrusted viewport destinations. */
            if (width > 0 && height > 0 && width <= INT32_MAX && height <= INT32_MAX) {
                int w = width < 1 ? 1 : (int)(width + .5);
                int h = height < 1 ? 1 : (int)(height + .5);
                if ((uint64_t)w * h <= 4096 * 4096) scaled = surface_image(surface, w, h);
            }
        }
    } else if (c->image && scale != 1) {
        int w = buffer->width, h = buffer->height;
        scaled = sample_image(c->image->data, (size_t)w * 4, c->image->format,
                              w, h, &(struct wlr_fbox){0, 0, w, h},
                              WL_OUTPUT_TRANSFORM_NORMAL, w * scale + .5, h * scale + .5);
    }
    if (!out) {
        if (sprite->image) x12_pixels_unref(sprite->image);
        sprite->image = scaled ? scaled : c->image ? x12_pixels_ref(c->image) : NULL;
        return;
    }
    if (scaled) buffer = &scaled->buffer;
    int hx, hy;
    if (!scaled_hotspot(c, scale, &hx, &hy))
        wlr_output_cursor_set_buffer(out, NULL, 0, 0);
    else
        wlr_output_cursor_set_buffer(out, buffer, hx, hy);
    if (scaled) x12_pixels_unref(scaled);
}

/* A cursor isn't a scene node. Track its output membership independently
 * of the renderer so a backend switch doesn't cause a leave/enter pair. */
static void cursor_output_bound(struct wl_listener *listener, void *data)
{
    struct x12_sprite *sprite = wl_container_of(listener, sprite, output_bind);
    struct wlr_output_event_bind *event = data;
    struct wl_resource *surface = sprite->server->cursor_surface->resource;
    if (wl_resource_get_client(event->resource) == wl_resource_get_client(surface))
        wl_surface_send_enter(surface, event->resource);
}

static void cursor_output(struct x12_sprite *sprite, struct wlr_output *output)
{
    if (sprite->entered == output) return;
    struct wl_resource *surface = sprite->server->cursor_surface->resource;
    struct wl_client *client = wl_resource_get_client(surface);
    struct wl_resource *resource;
    if (sprite->entered) {
        wl_list_remove(&sprite->output_bind.link);
        wl_resource_for_each(resource, &sprite->entered->resources)
            if (wl_resource_get_client(resource) == client)
                wl_surface_send_leave(surface, resource);
    }
    sprite->entered = output;
    if (output) {
        sprite->output_bind.notify = cursor_output_bound;
        wl_signal_add(&output->events.bind, &sprite->output_bind);
        wl_resource_for_each(resource, &output->resources)
            if (wl_resource_get_client(resource) == client)
                wl_surface_send_enter(surface, resource);
    }
}

static void release_image(struct x12_sprite *sprite)
{
    if (sprite->backend) wlr_output_cursor_destroy(sprite->backend);
    if (sprite->image) x12_pixels_unref(sprite->image);
    sprite->backend = NULL;
    sprite->image = NULL;
    sprite->visible = false;
}

void x12_sprite_finish(struct x12_sprite *sprite)
{
    cursor_output(sprite, NULL);
    release_image(sprite);
}

static void damage_sprite(struct x12_sprite *sprite)
{
    if (!sprite->visible) return;
    struct wlr_output *output = sprite->scene->output;
    struct wlr_box image = {sprite->x, sprite->y, sprite->image->buffer.width,
                           sprite->image->buffer.height};
    struct wlr_damage_ring *ring = &sprite->scene->damage_ring;
    struct wlr_box bounds = {0, 0, ring->width, ring->height};
    if (!x12_box_intersection(&image, &image, &bounds)) return;
    pixman_region32_t *damage = &ring->current;
    if (!pixman_region32_union_rect(damage, damage, image.x, image.y, image.width, image.height))
        x12_scene_damage_all(sprite->scene);
    x12_output_schedule_frame(output);
}

static void sync_sprite(struct x12_sprite *sprite, bool update_image)
{
    struct x12_cursor *c = &sprite->server->cursor;
    struct wlr_scene_output *scene = sprite->scene;
    double x = c->x - scene->x, y = c->y - scene->y;
    if (sprite->backend) {
        wlr_output_cursor_move(sprite->backend, x, y);
        if (update_image) output_image(sprite);
        sprite->visible = sprite->backend->enabled && sprite->backend->visible;
        return;
    }
    /* Preserve subpixel motion for clients while only repainting when the
     * raster position changes. A hidden cursor needs no display frames. */
    double scale = scene->output->scale;
    int hx = 0, hy = 0;
    bool valid = scaled_hotspot(c, scale, &hx, &hy);
    int64_t left = (int64_t)(x * scale) - hx, top = (int64_t)(y * scale) - hy;
    valid = valid && left >= INT32_MIN && left <= INT32_MAX && top >= INT32_MIN && top <= INT32_MAX;
    if (!update_image && sprite->visible && valid &&
        sprite->x == (int)left && sprite->y == (int)top) return;
    damage_sprite(sprite);
    if (update_image) output_image(sprite);
    sprite->x = valid ? (int)left : 0;
    sprite->y = valid ? (int)top : 0;
    sprite->visible = valid && sprite->image &&
        left < scene->damage_ring.width && top < scene->damage_ring.height &&
        left + sprite->image->buffer.width > 0 && top + sprite->image->buffer.height > 0;
    damage_sprite(sprite);
}

/* The rendering path owns the cursor. Only physical outputs and frames
 * composed by the fallback renderer need a backend cursor. */
bool x12_sprite_renderer(struct x12_sprite *sprite, bool native)
{
    if (native == (sprite->backend == NULL)) return true;
    struct wlr_output_cursor *backend = NULL;
    if (!native) {
        backend = wlr_output_cursor_create(sprite->scene->output);
        if (!backend) return false;
    }
    release_image(sprite);
    sprite->backend = backend;
    sync_sprite(sprite, true);
    if (sprite->server->cursor_surface)
        cursor_output(sprite, sprite->visible ? sprite->scene->output : NULL);
    return true;
}

static void sync_outputs(struct x12_server *server, bool update_image)
{
    struct wlr_surface *surface = server->cursor_surface;
    struct x12_monitor *entry;
    wl_list_for_each(entry, &server->layout.outputs, link) {
        struct x12_sprite *sprite = x12_output_sprite(entry->output);
        sync_sprite(sprite, update_image);
        if (!surface) continue;
        cursor_output(sprite, sprite->visible ? entry->output : NULL);
        if (sprite->visible && update_image && !wl_list_empty(&surface->current.frame_callback_list))
            x12_output_schedule_frame(entry->output);
    }
}

/* Silent motion during capture and lock release must keep surface coordinates
 * in step with the actual movement after clipping to the monitor layout. */
void x12_cursor_move_focused(struct x12_server *server, double dx, double dy)
{
    struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
    double x = server->cursor.x, y = server->cursor.y;
    x12_cursor_warp(server, x + dx, y + dy);
    pointer->sx += server->cursor.x - x;
    pointer->sy += server->cursor.y - y;
}

void x12_cursor_warp(struct x12_server *server, double x, double y)
{
    if (x == server->cursor.x && y == server->cursor.y) return;
    double old_x = server->cursor.x, old_y = server->cursor.y;
    if (position(server, x, y) && (server->cursor.x != old_x || server->cursor.y != old_y))
        sync_outputs(server, false);
}

static void layout_changed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, cursor.layout);
    server->absolute_device = NULL;
    if (position(server, server->cursor.x, server->cursor.y))
        sync_outputs(server, true);
}

static void set_image(struct x12_server *server, struct x12_pixels *image, int x, int y)
{
    struct x12_cursor *c = &server->cursor;
    if (c->image) x12_pixels_unref(c->image);
    c->image = image;
    c->hotspot_x = x;
    c->hotspot_y = y;
    sync_outputs(server, true);
}

static int animate(void *data)
{
    struct x12_server *server = data;
    struct x12_cursor *c = &server->cursor;
    if (!c->shape) return 0;
    const struct x12_cursor_frame *frame = &c->shape->frames[c->frame];
    set_image(server, x12_pixels_ref(frame->image), frame->x, frame->y);
    if (c->shape->count > 1 && c->animation) {
        c->frame = (c->frame + 1) % c->shape->count;
        wl_event_source_timer_update(c->animation, frame->delay ? frame->delay : 1);
    }
    return 0;
}

const char *x12_resize_cursor(unsigned edges)
{
    switch (edges) {
    case WLR_EDGE_TOP | WLR_EDGE_LEFT:
    case WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT: return "nwse-resize";
    case WLR_EDGE_TOP | WLR_EDGE_RIGHT:
    case WLR_EDGE_BOTTOM | WLR_EDGE_LEFT: return "nesw-resize";
    case WLR_EDGE_LEFT:
    case WLR_EDGE_RIGHT: return "ew-resize";
    case WLR_EDGE_TOP:
    case WLR_EDGE_BOTTOM: return "ns-resize";
    default: return NULL;
    }
}

static const char *alias(const char *name)
{
    static const char *const pairs[][2] = {
        {"left_ptr", "default"}, {"arrow", "default"}, {"top_left_arrow", "default"},
        {"hand1", "pointer"}, {"hand2", "pointer"}, {"watch", "wait"}, {"clock", "wait"},
        {"xterm", "text"}, {"fleur", "move"}, {"cross", "crosshair"}, {"tcross", "crosshair"},
        {"sb_h_double_arrow", "ew-resize"}, {"sb_v_double_arrow", "ns-resize"},
        {"left_side", "ew-resize"}, {"right_side", "ew-resize"},
        {"top_side", "ns-resize"}, {"bottom_side", "ns-resize"},
        {"top_left_corner", "nwse-resize"}, {"bottom_right_corner", "nwse-resize"},
        {"top_right_corner", "nesw-resize"}, {"bottom_left_corner", "nesw-resize"},
    };
    for (size_t i = 0; i < sizeof(pairs) / sizeof(*pairs); ++i)
        if (!strcmp(name, pairs[i][0])) return pairs[i][1];
    return name;
}

static void detach(struct x12_server *server)
{
    struct x12_cursor *c = &server->cursor;
    if (c->shape && c->animation) wl_event_source_timer_update(c->animation, 0);
    c->shape = NULL;
    c->frame = 0;
    if (server->cursor_surface) {
        struct x12_monitor *entry;
        wl_list_for_each(entry, &server->layout.outputs, link)
            cursor_output(x12_output_sprite(entry->output), NULL);
        wl_list_remove(&c->commit.link);
        wl_list_remove(&c->destroy.link);
        server->cursor_surface = NULL;
    }
}

void x12_cursor_set_name(struct x12_server *server, const char *name)
{
    if (server->cursor_name == name) return;
    detach(server);
    server->cursor_name = name;
    if (!strcmp(name, "none")) {
        set_image(server, NULL, 0, 0);
        return;
    }
    struct x12_cursor *c = &server->cursor;
    c->shape = x12_theme_lookup(c->theme, name);
    const char *alternate = alias(name);
    if (!c->shape && alternate != name) c->shape = x12_theme_lookup(c->theme, alternate);
    if (!c->shape && strcmp(alternate, "default"))
        c->shape = x12_theme_builtin(c->theme, alternate);
    if (!c->shape) c->shape = x12_theme_lookup(c->theme, "default");
    if (!c->shape) c->shape = x12_theme_lookup(c->theme, "left_ptr");
    if (!c->shape) c->shape = x12_theme_builtin(c->theme, "default");
    animate(server);
}

static void surface_commit(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, cursor.commit);
    struct wlr_surface *surface = data;
    server->cursor.hotspot_x -= surface->current.dx;
    server->cursor.hotspot_y -= surface->current.dy;
    sync_outputs(server, true);
}

static void surface_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, cursor.destroy);
    detach(server);
    set_image(server, NULL, 0, 0);
}

void x12_cursor_set_surface(struct x12_server *server, struct wlr_surface *surface,
                            int hotspot_x, int hotspot_y)
{
    struct x12_cursor *c = &server->cursor;
    if (!surface || surface != server->cursor_surface) {
        detach(server);
        server->cursor_name = NULL;
        server->cursor_surface = surface;
        if (surface) {
            c->destroy.notify = surface_destroy;
            c->commit.notify = surface_commit;
            wl_signal_add(&surface->events.destroy, &c->destroy);
            wl_signal_add(&surface->events.commit, &c->commit);
        }
    }
    set_image(server, NULL, hotspot_x, hotspot_y);
}

void x12_cursor_init(struct x12_server *server)
{
    struct x12_cursor *c = &server->cursor;
    c->theme = x12_theme_create();
    c->x = c->y = 100;
    c->layout.notify = layout_changed;
    wl_signal_add(&server->layout.change, &c->layout);
    c->animation = wl_event_loop_add_timer(wl_display_get_event_loop(server->display),
                                            animate, server);
    x12_cursor_set_name(server, "default");
}

void x12_cursor_finish(struct x12_server *server)
{
    struct x12_cursor *c = &server->cursor;
    detach(server);
    if (c->image) x12_pixels_unref(c->image);
    x12_theme_destroy(c->theme);
    if (c->layout.link.next) wl_list_remove(&c->layout.link);
    if (c->animation) wl_event_source_remove(c->animation);
}
