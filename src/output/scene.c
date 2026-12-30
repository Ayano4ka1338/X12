#include "scene.h"
#include "../core/pixels.h"
#include "compose.h"
#include "virtual.h"
#include <drm_fourcc.h>
#include <stdlib.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_scene.h>

/* Borrow source buffers only for the synchronous composition pass. No
 * protocol objects or client-owned memory reach the presentation thread. */
static struct wlr_buffer *source_buffer(struct wlr_scene_buffer *node)
{
    struct wlr_client_buffer *client = wlr_client_buffer_get(node->buffer);
    return client ? client->source : node->buffer;
}

/* Restrict each shared-memory access to one visible layer. Different
 * clients can use different pools, including several views of one buffer. */
static bool map_client(struct x12_layer_image *layer)
{
    struct wlr_buffer *buffer = source_buffer(layer->source);
    void *pixels;
    uint32_t format;
    size_t stride;
    if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
                                          &pixels, &format, &stride)) return false;
    if (stride != layer->stride ||
        format != (layer->alpha ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888)) {
        wlr_buffer_end_data_ptr_access(buffer);
        return false;
    }
    layer->pixels = pixels;
    return true;
}

static void unmap_client(struct x12_layer_image *layer)
{
    wlr_buffer_end_data_ptr_access(source_buffer(layer->source));
    layer->pixels = NULL;
}

struct frame {
    struct x12_layer_image *layers;
    size_t count, capacity;
};

static struct x12_layer_image *append(struct frame *frame, int x, int y)
{
    if (frame->count == frame->capacity) {
        size_t n = frame->capacity ? frame->capacity * 2 : 32;
        void *layers = realloc(frame->layers, n * sizeof(*frame->layers));
        if (!layers) return NULL;
        frame->layers = layers;
        frame->capacity = n;
    }
    size_t i = frame->count++;
    frame->layers[i] = (struct x12_layer_image){.x = x, .y = y};
    return &frame->layers[i];
}

static bool crop(struct x12_layer_image *layer, const struct wlr_fbox *src, int w, int h)
{
    if (src->width > 0 && src->height > 0) {
        if (src->x < 0 || src->y < 0 || src->x + src->width > layer->width ||
            src->y + src->height > layer->height || src->x != (int)src->x ||
            src->y != (int)src->y || src->width != (int)src->width ||
            src->height != (int)src->height) return false;
        layer->offset = (size_t)src->y * (layer->stride / 4) + (size_t)src->x;
        layer->width = src->width;
        layer->height = src->height;
    }
    return (!w || w == layer->width) && (!h || h == layer->height);
}

static bool collect(struct frame *frame, struct wlr_scene_tree *tree, int px, int py)
{
    struct wlr_scene_node *node;
    wl_list_for_each(node, &tree->children, link) {
        if (!node->enabled) continue;
        int x = px + node->x, y = py + node->y;
        if (node->type == WLR_SCENE_NODE_TREE) {
            struct wlr_scene_tree *child = wl_container_of(node, child, node);
            if (!collect(frame, child, x, y)) return false;
        } else if (node->type == WLR_SCENE_NODE_RECT) {
            struct wlr_scene_rect *rect = wlr_scene_rect_from_node(node);
            if (!rect->width || !rect->height || !rect->color[3]) continue;
            if (rect->color[3] != 1) return false;
            struct x12_layer_image *layer = append(frame, x, y);
            if (!layer) return false;
            layer->width = rect->width;
            layer->height = rect->height;
            layer->color = 0xff000000u;
            for (int i = 0; i < 3; i++)
                layer->color |= (uint32_t)(rect->color[i] * 255 + 0.5f) << (16 - 8 * i);
        } else {
            struct wlr_scene_buffer *b = wlr_scene_buffer_from_node(node);
            if (!b->buffer && !b->texture) continue;
            if (!b->buffer || b->transform != WL_OUTPUT_TRANSFORM_NORMAL || b->opacity != 1)
                return false;
            struct wlr_buffer *src = source_buffer(b);
            if (!src || src->accessing_data_ptr) return false;
            struct x12_layer_image *layer = append(frame, x, y);
            if (!layer) return false;
            layer->source = b;
            uint32_t format;
            const struct x12_pixels *local = x12_pixels_from_buffer(src);
            if (local) {
                layer->pixels = local->data;
                layer->stride = (size_t)src->width * 4;
                format = local->format;
            } else {
                struct wlr_shm_attributes shm;
                if (!wlr_buffer_get_shm(src, &shm) || shm.stride <= 0) return false;
                layer->stride = shm.stride;
                format = shm.format;
                layer->map = map_client;
                layer->unmap = unmap_client;
            }
            if (format != DRM_FORMAT_XRGB8888 && format != DRM_FORMAT_ARGB8888) return false;
            layer->width = src->width;
            layer->height = src->height;
            layer->alpha = format == DRM_FORMAT_ARGB8888;
            if (!crop(layer, &b->src_box, b->dst_width, b->dst_height)) return false;
        }
    }
    return true;
}

static bool cursors(struct frame *frame, struct wlr_output *out)
{
    struct wlr_output_cursor *cursor;
    wl_list_for_each(cursor, &out->cursors, link) {
        if (!cursor->enabled || !cursor->visible || !cursor->texture) continue;
        if (cursor->transform != WL_OUTPUT_TRANSFORM_NORMAL ||
            !wlr_texture_is_pixman(cursor->texture)) return false;
        pixman_image_t *image = wlr_pixman_texture_get_image(cursor->texture);
        if (!image) return false;
        pixman_format_code_t format = pixman_image_get_format(image);
        if (format != PIXMAN_a8r8g8b8 && format != PIXMAN_x8r8g8b8) return false;
        struct x12_layer_image *layer = append(frame, (int)cursor->x - cursor->hotspot_x,
                                              (int)cursor->y - cursor->hotspot_y);
        if (!layer) return false;
        layer->pixels = pixman_image_get_data(image);
        layer->stride = pixman_image_get_stride(image);
        layer->width = pixman_image_get_width(image);
        layer->height = pixman_image_get_height(image);
        layer->alpha = format == PIXMAN_a8r8g8b8;
        if (!crop(layer, &cursor->src_box, cursor->width, cursor->height)) return false;
    }
    return true;
}

static bool native_output(struct wlr_output *out)
{
    return x12_is_virtual(out) && out->scale == 1 && out->transform == WL_OUTPUT_TRANSFORM_NORMAL;
}

bool x12_scene_capture(struct wlr_scene_output *scene, uint32_t *pixels,
                       const struct wlr_box *area, const struct wlr_box *part)
{
    if (!native_output(scene->output)) return false;
    struct frame frame = {0};
    pixman_region32_t region;
    pixman_region32_init_rect(&region, part->x - area->x, part->y - area->y,
                              part->width, part->height);
    bool ok = collect(&frame, &scene->scene->tree, -area->x, -area->y) &&
        x12_compose(pixels, (size_t)area->width * 4, area->width, area->height,
                    &region, frame.layers, frame.count);
    pixman_region32_fini(&region);
    free(frame.layers);
    return ok;
}

static bool render_frame(struct frame *frame, struct wlr_scene_output *scene,
                         struct wlr_output_state *state)
{
    struct wlr_output *out = scene->output;
    struct x12_pixels *page = x12_virtual_acquire(out);
    if (!page) return false;
    pixman_region32_t damage;
    pixman_region32_init(&damage);
    wlr_output_state_set_damage(state, &scene->damage_ring.current);
    wlr_damage_ring_rotate_buffer(&scene->damage_ring, &page->buffer, &damage);
    bool ok = x12_compose(page->data, (size_t)out->width * 4, out->width, out->height,
                          &damage, frame->layers, frame->count);
    pixman_region32_fini(&damage);
    if (ok) wlr_output_state_set_buffer(state, &page->buffer);
    return ok;
}

bool x12_scene_commit(struct wlr_scene_output *scene)
{
    struct wlr_output *out = scene->output;
    if (!native_output(out)) return wlr_scene_output_commit(scene, NULL);
    if (!out->needs_frame && !pixman_region32_not_empty(&scene->damage_ring.current))
        return true;
    struct frame frame = {0};
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    bool ok = collect(&frame, &scene->scene->tree, -scene->x, -scene->y) &&
        cursors(&frame, out) && render_frame(&frame, scene, &state);
    if (ok) {
        struct wlr_scene_output_sample_event sample = {.output = scene};
        for (size_t i = 0; i < frame.count; i++) {
            struct wlr_scene_buffer *node = frame.layers[i].source;
            if (node && node->primary_output == scene)
                wl_signal_emit_mutable(&node->events.output_sample, &sample);
        }
    }
    free(frame.layers);
    if (ok) ok = wlr_output_commit_state(out, &state);
    /* Only invalidate history if render_frame already rotated it. */
    if (!ok && (state.committed & WLR_OUTPUT_STATE_DAMAGE))
        wlr_damage_ring_add_whole(&scene->damage_ring);
    wlr_output_state_finish(&state);
    return ok || wlr_scene_output_commit(scene, NULL);
}
