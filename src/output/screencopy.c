#define _POSIX_C_SOURCE 200809L
#include "screencopy.h"
#include "screencopy-server.h"
#include "scene.h"
#include "../core/geometry.h"
#include "../core/pixels.h"
#include "../server/server.h"
#include <drm_fourcc.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_output.h>

struct reader {
    struct x12_server *server;
    struct wl_list histories;
    unsigned refs;
};

/* Damage is relative to the last successful copy by this manager, including
 * changes between the destruction of one frame and creation of the next. */
struct history {
    struct wl_list link;
    struct wlr_output *output;
    struct wl_listener commit, destroy;
    pixman_region32_t damage;
};

struct frame {
    struct reader *reader;
    struct history *history;
    struct wl_resource *resource;
    struct wlr_buffer *target;
    struct wlr_box box;
    struct wl_listener commit, destroy, redraw;
    int width, height;
    float scale;
    enum wl_output_transform transform;
    bool overlay, dma, locked, used, damage;
};

static void drop_history(struct history *h)
{
    wl_list_remove(&h->link);
    wl_list_remove(&h->destroy.link);
    wl_list_remove(&h->commit.link);
    pixman_region32_fini(&h->damage);
    free(h);
}

static void lost_output(struct wl_listener *listener, void *data)
{
    (void)data;
    struct history *h = wl_container_of(listener, h, destroy);
    /* The manager may still have outstanding frames for this output. */
    h->output = NULL;
    wl_list_remove(&h->destroy.link);
    wl_list_remove(&h->commit.link);
    wl_list_init(&h->destroy.link);
    wl_list_init(&h->commit.link);
}

static void track_damage(struct wl_listener *listener, void *data)
{
    struct history *h = wl_container_of(listener, h, commit);
    const struct wlr_output_event_commit *event = data;
    const struct wlr_output_state *s = event->state;
    if (s->committed & (WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_TRANSFORM |
                        WLR_OUTPUT_STATE_SCALE | WLR_OUTPUT_STATE_ENABLED) ||
        ((s->committed & WLR_OUTPUT_STATE_BUFFER) && !(s->committed & WLR_OUTPUT_STATE_DAMAGE)))
        pixman_region32_reset(&h->damage, &(pixman_box32_t){0, 0, h->output->width, h->output->height});
    else if (s->committed & WLR_OUTPUT_STATE_DAMAGE)
        pixman_region32_union(&h->damage, &h->damage, &s->damage);
}

static struct history *history_for(struct reader *reader, struct wlr_output *out)
{
    struct history *h, *tmp;
    wl_list_for_each_safe(h, tmp, &reader->histories, link) {
        if (!h->output) drop_history(h);
        else if (h->output == out) return h;
    }
    h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    h->output = out;
    pixman_region32_init_rect(&h->damage, 0, 0, out->width, out->height);
    wl_list_insert(&reader->histories, &h->link);
    h->commit.notify = track_damage;
    h->destroy.notify = lost_output;
    wl_signal_add(&out->events.commit, &h->commit);
    wl_signal_add(&out->events.destroy, &h->destroy);
    return h;
}

static void unref(struct reader *reader)
{
    if (--reader->refs) return;
    struct history *h, *tmp;
    wl_list_for_each_safe(h, tmp, &reader->histories, link) drop_history(h);
    free(reader);
}

static void finish(struct frame *f)
{
    wl_list_remove(&f->commit.link);
    wl_list_remove(&f->redraw.link);
    wl_list_remove(&f->destroy.link);
    struct wlr_output *out = f->history->output;
    if (f->locked && out) {
        if (f->overlay) wlr_output_lock_software_cursors(out, false);
        wlr_output_lock_attach_render(out, false);
    }
    if (f->target) wlr_buffer_unlock(f->target);
    wl_resource_set_user_data(f->resource, NULL);
    unref(f->reader);
    free(f);
}

static void fail(struct frame *f)
{
    zwlr_screencopy_frame_v1_send_failed(f->resource);
    finish(f);
}

static void frame_destroy(struct wl_resource *res)
{
    struct frame *f = wl_resource_get_user_data(res);
    if (f) finish(f);
}

static void output_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct frame *f = wl_container_of(listener, f, destroy);
    fail(f);
}

static bool copy_texture(struct frame *f, struct wlr_buffer *source)
{
    struct wlr_renderer *renderer = f->reader->server->renderer;
    struct wlr_texture *texture = wlr_texture_from_buffer(renderer, source);
    if (!texture) return false;
    bool ok = false;
    if (f->dma) {
        struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(renderer, f->target, NULL);
        if (pass) {
            wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
                .texture = texture, .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
                .src_box = {f->box.x, f->box.y, f->box.width, f->box.height},
                .dst_box = {0, 0, f->box.width, f->box.height},
            });
            ok = wlr_render_pass_submit(pass);
        }
    } else {
        void *ptr;
        uint32_t format;
        size_t stride;
        if (wlr_buffer_begin_data_ptr_access(f->target, WLR_BUFFER_DATA_PTR_ACCESS_WRITE,
                                             &ptr, &format, &stride)) {
            ok = wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options){
                .data = ptr, .format = format, .stride = stride, .src_box = f->box,
            });
            wlr_buffer_end_data_ptr_access(f->target);
        }
    }
    wlr_texture_destroy(texture);
    return ok;
}

static void complete(struct frame *f, const struct timespec *when)
{
    struct wlr_box b = f->box;
    zwlr_screencopy_frame_v1_send_flags(f->resource, 0);
    if (f->damage) {
        pixman_region32_t region;
        pixman_region32_init_rect(&region, b.x, b.y, b.width, b.height);
        pixman_region32_intersect(&region, &region, &f->history->damage);
        int n;
        pixman_box32_t *rects = pixman_region32_rectangles(&region, &n);
        for (int i = 0; i < n; i++) {
            pixman_box32_t r = rects[i];
            zwlr_screencopy_frame_v1_send_damage(f->resource, r.x1 - b.x, r.y1 - b.y,
                                                  r.x2 - r.x1, r.y2 - r.y1);
        }
        pixman_region32_subtract(&f->history->damage, &f->history->damage, &region);
        pixman_region32_fini(&region);
    }
    uint64_t sec = when->tv_sec;
    zwlr_screencopy_frame_v1_send_ready(f->resource, sec >> 32, sec, when->tv_nsec);
    finish(f);
}

static bool dirty(struct frame *f)
{
    struct wlr_box b = f->box;
    pixman_box32_t bounds = {b.x, b.y, b.x + b.width, b.y + b.height};
    return pixman_region32_contains_rectangle(&f->history->damage, &bounds) != PIXMAN_REGION_OUT;
}

/* The software page already contains the pointer. Recompose just the pixels
 * hidden by it without mutating a page owned by the display. */
static bool native_copy(struct frame *f, const struct x12_pixels *page, struct x12_sprite *sprite)
{
    struct wlr_box b = f->box;
    size_t pitch = page->buffer.width;
    const uint32_t *src = page->data + b.y * pitch + b.x;
    struct wlr_box patch = {0};
    uint32_t *clean = NULL;
    if (!f->overlay && sprite->visible) {
        struct wlr_box cursor = {sprite->x, sprite->y, sprite->image->buffer.width,
                                 sprite->image->buffer.height};
        if (x12_box_intersection(&patch, &cursor, &b)) {
            clean = malloc((size_t)patch.width * patch.height * 4);
            if (!clean) return false;
            struct wlr_box area = {patch.x + sprite->scene->x, patch.y + sprite->scene->y,
                                   patch.width, patch.height};
            if (!x12_scene_capture(sprite->scene, clean, &area, &area)) {
                free(clean);
                return false;
            }
        }
    }

    void *ptr;
    uint32_t format;
    size_t stride;
    bool ok = wlr_buffer_begin_data_ptr_access(f->target, WLR_BUFFER_DATA_PTR_ACCESS_WRITE,
                                                &ptr, &format, &stride);
    if (ok) {
        for (int y = 0; y < b.height; y++) {
            uint32_t *row = (uint32_t *)((char *)ptr + y * stride);
            const uint32_t *line = src + y * pitch;
            int py = b.y + y - patch.y;
            if (!clean || py < 0 || py >= patch.height) {
                memcpy(row, line, (size_t)b.width * 4);
                continue;
            }
            int left = patch.x - b.x, right = left + patch.width;
            memcpy(row, line, (size_t)left * 4);
            memcpy(row + left, clean + (size_t)py * patch.width, (size_t)patch.width * 4);
            memcpy(row + right, line + right, (size_t)(b.width - right) * 4);
        }
        wlr_buffer_end_data_ptr_access(f->target);
    }
    free(clean);
    return ok;
}

/* Build a cursor-free fallback after the renderer has finished its commit. */
static void redraw(struct wl_listener *listener, void *data)
{
    (void)data;
    struct frame *f = wl_container_of(listener, f, redraw);
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    bool ok = x12_capture_clean_frame(f->history->output, &state) && copy_texture(f, state.buffer);
    wlr_output_state_finish(&state);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (ok) complete(f, &now);
    else fail(f);
}

static void committed(struct wl_listener *listener, void *data)
{
    struct frame *f = wl_container_of(listener, f, commit);
    const struct wlr_output_event_commit *event = data;
    struct wlr_output *out = event->output;
    if (!out->enabled || out->width != f->width || out->height != f->height ||
        out->scale != f->scale || out->transform != f->transform) {
        fail(f);
        return;
    }
    if (!f->target || !(event->state->committed & WLR_OUTPUT_STATE_BUFFER) ||
        (f->damage && !dirty(f)) || f->redraw.notify) return;
    struct wlr_buffer *source = event->state->buffer;
    if (!source || source->width != f->width || source->height != f->height) {
        fail(f);
        return;
    }
    struct x12_sprite *sprite = x12_output_sprite(out);
    const struct x12_pixels *page = x12_pixels_from_buffer(source);
    bool ok;
    if (page && !f->dma && !sprite->backend)
        ok = native_copy(f, page, sprite);
    else if (!f->overlay && sprite->visible && out->hardware_cursor != sprite->backend) {
        f->redraw.notify = redraw;
        wl_signal_add(&out->events.frame, &f->redraw);
        wlr_output_schedule_frame(out);
        return;
    } else ok = copy_texture(f, source);
    if (ok) complete(f, event->when);
    else fail(f);
}

static void request_copy(struct wl_resource *res, struct wl_resource *buffer, bool damage)
{
    struct frame *f = wl_resource_get_user_data(res);
    if (!f) return; /* Output disappeared while the client prepared its buffer. */
    if (f->used) {
        wl_resource_post_error(res, ZWLR_SCREENCOPY_FRAME_V1_ERROR_ALREADY_USED, "frame already used");
        return;
    }
    f->used = true;
    f->damage = damage;
    f->target = wlr_buffer_try_from_resource(buffer);
    struct wlr_shm_attributes shm;
    struct wlr_dmabuf_attributes dma;
    bool valid = f->target && f->target->width == f->box.width && f->target->height == f->box.height;
    if (valid && wlr_buffer_get_shm(f->target, &shm))
        valid = shm.format == DRM_FORMAT_XRGB8888 && shm.stride == f->box.width * 4;
    else if (valid) {
        f->dma = true;
        valid = wl_resource_get_version(res) >= 3 &&
            (f->reader->server->renderer->render_buffer_caps & WLR_BUFFER_CAP_DMABUF) &&
            wlr_buffer_get_dmabuf(f->target, &dma) && dma.format == DRM_FORMAT_XRGB8888;
    }
    if (!valid) {
        wl_resource_post_error(res, ZWLR_SCREENCOPY_FRAME_V1_ERROR_INVALID_BUFFER,
                               "buffer does not match advertised format and dimensions");
        return;
    }
    struct wlr_output *out = f->history->output;
    f->locked = true;
    wlr_output_lock_attach_render(out, true);
    if (f->overlay) wlr_output_lock_software_cursors(out, true);
    if (!damage || dirty(f)) wlr_output_schedule_frame(out);
}

static void copy(struct wl_client *client, struct wl_resource *res, struct wl_resource *buffer)
{
    (void)client;
    request_copy(res, buffer, false);
}

static void copy_with_damage(struct wl_client *client, struct wl_resource *res,
                             struct wl_resource *buffer)
{
    (void)client;
    request_copy(res, buffer, true);
}

static void release(struct wl_client *client, struct wl_resource *res)
{
    (void)client;
    wl_resource_destroy(res);
}

static bool clip_region(struct frame *f, const struct wlr_box *region)
{
    struct x12_axes axes = x12_buffer_axes(f->transform);
    int w = axes.swap ? f->height : f->width, h = axes.swap ? f->width : f->height;
    struct wlr_box logical = {0, 0, w / f->scale, h / f->scale}, part;
    if (!x12_box_intersection(&part, region, &logical)) return false;
    int x = part.x * f->scale + .5, y = part.y * f->scale + .5;
    int right = part.x + part.width == logical.width ? w : (part.x + part.width) * f->scale + .5;
    int bottom = part.y + part.height == logical.height ? h : (part.y + part.height) * f->scale + .5;
    struct wlr_box b = axes.swap ? (struct wlr_box){y, x, bottom - y, right - x} :
                                   (struct wlr_box){x, y, right - x, bottom - y};
    if (axes.reverse_x) b.x = f->width - b.x - b.width;
    if (axes.reverse_y) b.y = f->height - b.y - b.height;
    f->box = b;
    return !x12_box_empty(&b);
}

static void capture(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                    int32_t overlay, struct wl_resource *output, const struct wlr_box *region)
{
    static const struct zwlr_screencopy_frame_v1_interface impl = {
        .copy = copy, .copy_with_damage = copy_with_damage, .destroy = release,
    };
    int version = wl_resource_get_version(manager);
    struct wl_resource *res = wl_resource_create(client, &zwlr_screencopy_frame_v1_interface,
                                                  version, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &impl, NULL, frame_destroy);
    struct wlr_output *out = wlr_output_from_resource(output);
    if (!out || !out->enabled || !out->data) {
        zwlr_screencopy_frame_v1_send_failed(res);
        return;
    }
    struct frame *f = calloc(1, sizeof(*f));
    struct reader *reader = wl_resource_get_user_data(manager);
    if (!f || !(f->history = history_for(reader, out))) {
        free(f);
        wl_client_post_no_memory(client);
        return;
    }
    reader->refs++;
    f->reader = reader;
    f->resource = res;
    f->overlay = overlay != 0;
    f->width = out->width;
    f->height = out->height;
    f->scale = out->scale;
    f->transform = out->transform;
    f->box = (struct wlr_box){0, 0, out->width, out->height};
    wl_resource_set_user_data(res, f);
    f->commit.notify = committed;
    f->destroy.notify = output_destroy;
    wl_list_init(&f->redraw.link);
    wl_signal_add(&out->events.commit, &f->commit);
    wl_signal_add(&out->events.destroy, &f->destroy);
    if (region && !clip_region(f, region)) {
        fail(f);
        return;
    }
    zwlr_screencopy_frame_v1_send_buffer(res, WL_SHM_FORMAT_XRGB8888,
                                         f->box.width, f->box.height, f->box.width * 4);
    if (version >= 3) {
        if (reader->server->renderer->render_buffer_caps & WLR_BUFFER_CAP_DMABUF)
            zwlr_screencopy_frame_v1_send_linux_dmabuf(res, DRM_FORMAT_XRGB8888,
                                                       f->box.width, f->box.height);
        zwlr_screencopy_frame_v1_send_buffer_done(res);
    }
}

static void full(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                 int32_t overlay, struct wl_resource *output)
{
    capture(client, manager, id, overlay, output, NULL);
}

static void region(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                   int32_t overlay, struct wl_resource *output,
                   int32_t x, int32_t y, int32_t width, int32_t height)
{
    capture(client, manager, id, overlay, output, &(struct wlr_box){x, y, width, height});
}

static void manager_destroy(struct wl_resource *res)
{
    unref(wl_resource_get_user_data(res));
}

static void bind_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct zwlr_screencopy_manager_v1_interface impl = {
        .capture_output = full, .capture_output_region = region, .destroy = release,
    };
    struct reader *reader = calloc(1, sizeof(*reader));
    struct wl_resource *res = wl_resource_create(client, &zwlr_screencopy_manager_v1_interface,
                                                  version, id);
    if (!reader || !res) {
        free(reader);
        wl_client_post_no_memory(client);
        return;
    }
    reader->refs = 1;
    reader->server = data;
    wl_list_init(&reader->histories);
    wl_resource_set_implementation(res, &impl, reader, manager_destroy);
}

bool x12_screencopy_init(struct x12_server *server)
{
    return wl_global_create(server->display, &zwlr_screencopy_manager_v1_interface, 3,
                            server, bind_manager) != NULL;
}
