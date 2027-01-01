#define _POSIX_C_SOURCE 200809L
#include "frame.h"
#include "screencopy.h"
#include "compose.h"
#include "screencopy-server.h"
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
    struct wl_list clean_link;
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
    wl_list_remove(&f->clean_link);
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

/* Read packed CPU frames directly. DMA-BUF synchronization and opaque
 * layouts remain the renderer's responsibility. The destination is XRGB. */
bool x12_read_frame(struct wlr_renderer *renderer, struct wlr_buffer *source,
                    const struct wlr_box *box, void *dst, size_t stride)
{
    if (x12_box_empty(box) || box->x < 0 || box->y < 0 ||
        box->x > source->width - box->width || box->y > source->height - box->height ||
        stride / 4 < (size_t)box->width || source->accessing_data_ptr) return false;

    void *data;
    uint32_t code;
    size_t pitch;
    struct wlr_dmabuf_attributes dma;
    if (!wlr_buffer_get_dmabuf(source, &dma) &&
        wlr_buffer_begin_data_ptr_access(source, WLR_BUFFER_DATA_PTR_ACCESS_READ,
                                         &data, &code, &pitch)) {
        struct x12_format format = x12_format(code);
        bool ok = format.bytes && pitch / format.bytes >= (size_t)source->width;
        for (int y = 0; ok && y < box->height; y++) {
            const uint8_t *src = (const uint8_t *)data + (box->y + y) * pitch +
                (size_t)box->x * format.bytes;
            uint8_t *row = (uint8_t *)dst + y * stride;
            if (code == DRM_FORMAT_XRGB8888 || code == DRM_FORMAT_ARGB8888) {
                memcpy(row, src, (size_t)box->width * 4);
            } else {
                for (int x = 0; x < box->width; x++, src += format.bytes) {
                    uint32_t pixel = x12_read_pixel(src, format);
                    memcpy(row + (size_t)x * 4, &pixel, 4);
                }
            }
        }
        wlr_buffer_end_data_ptr_access(source);
        if (ok) return true;
    }

    struct wlr_texture *texture = wlr_texture_from_buffer(renderer, source);
    if (!texture) return false;
    bool ok = wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options){
        .data = dst, .format = DRM_FORMAT_XRGB8888, .stride = stride, .src_box = *box,
    });
    wlr_texture_destroy(texture);
    return ok;
}

static bool copy_frame(struct frame *f, struct wlr_buffer *source)
{
    struct wlr_renderer *renderer = f->reader->server->renderer;
    if (!f->dma) {
        void *ptr;
        uint32_t format;
        size_t stride;
        if (!wlr_buffer_begin_data_ptr_access(f->target, WLR_BUFFER_DATA_PTR_ACCESS_WRITE,
                                              &ptr, &format, &stride)) return false;
        bool ok = format == DRM_FORMAT_XRGB8888 &&
            x12_read_frame(renderer, source, &f->box, ptr, stride);
        wlr_buffer_end_data_ptr_access(f->target);
        return ok;
    }

    struct wlr_texture *texture = wlr_texture_from_buffer(renderer, source);
    if (!texture) return false;
    struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(renderer, f->target, NULL);
    if (pass) {
        wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
            .texture = texture, .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
            .src_box = {f->box.x, f->box.y, f->box.width, f->box.height},
            .dst_box = {0, 0, f->box.width, f->box.height},
        });
    }
    bool ok = pass && wlr_render_pass_submit(pass);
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

/* Bound the snapshot by the portions of the cursor requested by readers.
 * Each capture box is already clipped to the output in buffer coordinates. */
bool x12_screencopy_clip(struct x12_copies *copies, struct wlr_box *cursor)
{
    struct wlr_box requested = {0};
    struct frame *f;
    wl_list_for_each(f, &copies->clean, clean_link) {
        struct wlr_box part;
        if (x12_box_intersection(&part, cursor, &f->box))
            x12_box_extend(&requested, &part);
    }
    *cursor = requested;
    return !x12_box_empty(cursor);
}

/* All readers of this commit share the same cursor-free pixels. Copy only
 * the intersection for partial captures, leaving the display page intact. */
static bool native_copy(struct frame *f, const struct x12_pixels *page,
                        const struct x12_layer_snapshot *patch)
{
    struct wlr_box b = f->box, part = {0};
    if (!f->overlay && patch) {
        struct wlr_box saved = {patch->x, patch->y, patch->width, patch->height};
        if (x12_box_intersection(&part, &saved, &b) && !patch->pixels) return false;
    }

    void *ptr;
    uint32_t format;
    size_t stride;
    if (!wlr_buffer_begin_data_ptr_access(f->target, WLR_BUFFER_DATA_PTR_ACCESS_WRITE,
                                          &ptr, &format, &stride)) return false;
    size_t pitch = page->buffer.width;
    const uint32_t *src = page->data + b.y * pitch + b.x;
    for (int y = 0; y < b.height; y++) {
        uint8_t *row = (uint8_t *)ptr + y * stride;
        const uint32_t *line = src + y * pitch;
        int py = b.y + y - part.y;
        if (py < 0 || py >= part.height) {
            memcpy(row, line, (size_t)b.width * 4);
            continue;
        }
        int left = part.x - b.x, right = left + part.width;
        const uint32_t *clean = patch->pixels +
            (size_t)(b.y + y - patch->y) * patch->width + (part.x - patch->x);
        memcpy(row, line, (size_t)left * 4);
        memcpy(row + left * 4, clean, (size_t)part.width * 4);
        memcpy(row + right * 4, line + right, (size_t)(b.width - right) * 4);
    }
    wlr_buffer_end_data_ptr_access(f->target);
    return true;
}

/* Build a cursor-free fallback after the renderer has finished its commit. */
static void redraw(struct wl_listener *listener, void *data)
{
    (void)data;
    struct frame *f = wl_container_of(listener, f, redraw);
    struct wlr_output_state state;
    x12_output_state_init(&state);
    bool ok = x12_capture_clean_frame(f->history->output, &state) && copy_frame(f, state.buffer);
    x12_output_state_finish(&state);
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
        ok = native_copy(f, page, x12_output_copies(out)->patch);
    else if (!f->overlay && sprite->visible &&
             (!sprite->backend || out->hardware_cursor != sprite->backend)) {
        f->redraw.notify = redraw;
        wl_signal_add(&out->events.frame, &f->redraw);
        x12_output_schedule_frame(out);
        return;
    } else ok = copy_frame(f, source);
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
    else if (!f->dma) wl_list_insert(&x12_output_copies(out)->clean, &f->clean_link);
    if (!damage || dirty(f)) x12_output_schedule_frame(out);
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
    if (!x12_scale_box(&part, f->scale, w, h)) return false;
    f->box = x12_buffer_box(axes, f->width, f->height, part);
    return !x12_box_empty(&f->box);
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
    wl_list_init(&f->clean_link);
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
