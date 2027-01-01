#include "frame.h"
#include "scene.h"
#include "screencopy.h"
#include "../core/geometry.h"
#include "../core/pixels.h"
#include "compose.h"
#include "virtual.h"
#include <drm_fourcc.h>
#include <stdlib.h>
#include "../input/cursor.h"
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_scene.h>

/* A single immutable pixel also represents the fill on renderer-backed
 * outputs. Native composition expands the color directly into damaged spans. */
struct x12_pixels *x12_solid_pixel(uint32_t argb)
{
    struct x12_pixels *pixel = x12_pixels_create(1, 1);
    if (!pixel) return NULL;
    if ((argb >> 24) != 255) pixel->format = DRM_FORMAT_ARGB8888;
    *pixel->data = argb;
    return pixel;
}

/* An unpainted X11 background still defines a pointer target. */
static bool fill_input(struct wlr_scene_buffer *fill, double *x, double *y)
{
    return *x >= 0 && *y >= 0 && *x < fill->dst_width && *y < fill->dst_height;
}

struct wlr_scene_buffer *x12_scene_fill(struct wlr_scene_tree *parent,
                                        int width, int height, uint32_t argb)
{
    struct x12_pixels *pixel = argb ? x12_solid_pixel(argb) : NULL;
    if (argb && !pixel) return NULL;
    struct wlr_scene_buffer *fill = wlr_scene_buffer_create(parent, pixel ? &pixel->buffer : NULL);
    if (pixel) x12_pixels_unref(pixel);
    if (fill) {
        fill->point_accepts_input = fill_input;
        wlr_scene_buffer_set_filter_mode(fill, WLR_SCALE_FILTER_NEAREST);
        wlr_scene_buffer_set_dest_size(fill, width, height);
    }
    return fill;
}

/* Resolve a relative placement or an edge of the mixed X11/Wayland stack
 * to its predecessor. Let the render tree damage the affected area. */
void x12_scene_stack(struct wlr_scene_node *node, struct wlr_scene_node *sibling,
                     enum x12_stack_position position)
{
    if (!node->parent || node == sibling || (sibling && sibling->parent != node->parent))
        return;
    struct wl_list *children = &node->parent->children;
    struct wl_list *after;
    if (sibling)
        after = position == X12_ABOVE ? &sibling->link : sibling->link.prev;
    else
        after = position == X12_ABOVE ? children->prev : children;
    if (after == &node->link || after == node->link.prev) return;
    if (after == children) {
        wlr_scene_node_lower_to_bottom(node);
    } else {
        struct wlr_scene_node *previous = wl_container_of(after, previous, link);
        wlr_scene_node_place_above(node, previous);
    }
}

/* Disabled ancestors exclude a node from input, but callers translating
 * coordinates still need its origin while it is unmapped. */
bool x12_scene_origin(const struct wlr_scene_node *node, int *x, int *y)
{
    bool enabled = true;
    *x = *y = 0;
    for (;;) {
        *x += node->x;
        *y += node->y;
        enabled &= node->enabled;
        if (!node->parent) return enabled;
        node = &node->parent->node;
    }
}

static struct wlr_box buffer_bounds(const struct wlr_scene_buffer *b, int x, int y)
{
    if (b->dst_width && b->dst_height)
        return (struct wlr_box){x, y, b->dst_width, b->dst_height};
    if (b->transform & 1)
        return (struct wlr_box){x, y, b->buffer_height, b->buffer_width};
    return (struct wlr_box){x, y, b->buffer_width, b->buffer_height};
}

/* Walk front to back so translucent and input-transparent surfaces can
 * pass a pointer event through to a sibling below them. */
struct wlr_scene_node *x12_scene_hit(struct wlr_scene_node *node, const struct wlr_scene_node *ignore,
                                      double x, double y,
                                      double *sx, double *sy)
{
    if (!node->enabled || node == ignore) return NULL;
    x -= node->x;
    y -= node->y;
    if (node->type == WLR_SCENE_NODE_TREE) {
        struct wlr_scene_tree *tree = wl_container_of(node, tree, node);
        struct wlr_scene_node *child;
        wl_list_for_each_reverse(child, &tree->children, link) {
            struct wlr_scene_node *hit = x12_scene_hit(child, ignore, x, y, sx, sy);
            if (hit) return hit;
        }
        return NULL;
    }
    if (node->type != WLR_SCENE_NODE_BUFFER || x < 0 || y < 0) return NULL;
    struct wlr_scene_buffer *b = wl_container_of(node, b, node);
    if (!b->buffer && !b->texture && !b->point_accepts_input) return NULL;
    struct wlr_box bounds = buffer_bounds(b, 0, 0);
    if (x >= bounds.width || y >= bounds.height) return NULL;
    if (b->point_accepts_input && !b->point_accepts_input(b, &x, &y)) return NULL;
    *sx = x;
    *sy = y;
    return node;
}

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
    struct x12_pixel_map map;
    if (!x12_pixels_read(buffer, &map)) return false;
    if (map.stride != layer->stride || map.format != layer->format.code) {
        x12_pixels_end(buffer);
        return false;
    }
    layer->pixels = map.data;
    return true;
}

static void unmap_client(struct x12_layer_image *layer)
{
    x12_pixels_end(source_buffer(layer->source));
    layer->pixels = NULL;
}

struct frame {
    /* Logical X11 reads have no output scale. */
    const struct wlr_output *output;
    struct wlr_box clip;
    pixman_region32_t unsupported;
    struct x12_layer_snapshot patch;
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

static bool set_view(struct x12_layer_image *layer, const struct wlr_scene_buffer *node,
                     int width, int height)
{
    struct wlr_fbox src = node->src_box;
    if (src.width == 0 && src.height == 0)
        src = (struct wlr_fbox){0, 0, width, height};
    if (!(src.x >= 0 && src.y >= 0 && src.width > 0 && src.height > 0 &&
          src.x + src.width <= width && src.y + src.height <= height) ||
        layer->stride / layer->format.bytes < (size_t)width) return false;

    struct x12_axes axes = x12_buffer_axes(node->transform);
    bool swap = axes.swap;
    bool exact = src.x == (int)src.x && src.y == (int)src.y &&
        src.width == (swap ? layer->height : layer->width) &&
        src.height == (swap ? layer->width : layer->height);
    if (exact && node->transform == WL_OUTPUT_TRANSFORM_NORMAL) {
        layer->offset = (size_t)src.y * layer->stride + (size_t)src.x * layer->format.bytes;
        return true;
    }

    /* Apply the inverse buffer transform to the viewport. The source box
     * is already expressed in buffer pixels, including the surface scale. */
    layer->buffer_width = width;
    layer->buffer_height = height;
    layer->nearest = exact || node->filter_mode == WLR_SCALE_FILTER_NEAREST;
    double dx = src.width / (swap ? layer->height : layer->width);
    double dy = src.height / (swap ? layer->width : layer->height);
    if (axes.reverse_x) dx = -dx;
    if (axes.reverse_y) dy = -dy;
    layer->sx = src.x + (axes.reverse_x ? src.width : 0) + dx * .5;
    layer->sy = src.y + (axes.reverse_y ? src.height : 0) + dy * .5;
    if (swap) {
        layer->yx = dx;
        layer->xy = dy;
    } else {
        layer->xx = dx;
        layer->yy = dy;
    }
    return true;
}

static bool prepare_buffer(struct x12_layer_image *layer, struct wlr_scene_buffer *b)
{
    if (!b->buffer || b->opacity != 1) return false;
    struct wlr_buffer *src = source_buffer(b);
    if (!src || src->accessing_data_ptr) return false;
    const struct x12_pixels *local = x12_pixels_from_buffer(src);
    if (local && src->width == 1 && src->height == 1 &&
        local->format == DRM_FORMAT_XRGB8888) {
        layer->color = 0xff000000u | *local->data;
        return true;
    }
    uint32_t format;
    layer->source = b;
    if (local) {
        layer->pixels = local->data;
        layer->stride = (size_t)src->width * 4;
        format = local->format;
    } else {
        struct wlr_shm_attributes shm;
        if (!x12_pixels_shm(src, &shm) || shm.stride <= 0) return false;
        layer->stride = shm.stride;
        format = shm.format;
        layer->map = map_client;
        layer->unmap = unmap_client;
    }
    layer->format = x12_format(format);
    if (!layer->format.bytes) return false;
    return set_view(layer, b, src->width, src->height);
}

/* Paint order lets later opaque surfaces hide an unsupported buffer.
 * Only the portion inside the output or capture rectangle matters. */
static bool collect_buffer(struct frame *frame, struct wlr_scene_buffer *b, int x, int y)
{
    if ((!b->buffer && !b->texture) || b->opacity == 0) return true;
    struct wlr_box box = buffer_bounds(b, x, y), visible;
    if (x12_box_empty(&box)) return true;
    const struct wlr_output *out = frame->output;
    if (out && out->scale != 1) {
        int width = frame->clip.width, height = frame->clip.height;
        if (x >= width / out->scale || y >= height / out->scale ||
            x <= -box.width || y <= -box.height) return true;
        if (!x12_scale_box(&box, out->scale, width, height)) return false;
    }
    if (!x12_box_intersection(&visible, &box, &frame->clip)) return true;

    struct x12_layer_image *layer = append(frame, box.x, box.y);
    if (!layer) return false;
    layer->width = box.width;
    layer->height = box.height;
    pixman_region32_t *blocked = &frame->unsupported;
    if (!prepare_buffer(layer, b)) {
        frame->count--;
        return pixman_region32_union_rect(blocked, blocked, visible.x, visible.y,
                                          visible.width, visible.height);
    }
    if (layer->format.alpha || !pixman_region32_not_empty(blocked)) return true;
    pixman_region32_t cover;
    pixman_region32_init_rect(&cover, visible.x, visible.y, visible.width, visible.height);
    bool ok = pixman_region32_subtract(blocked, blocked, &cover);
    pixman_region32_fini(&cover);
    return ok;
}

static bool collect_tree(struct frame *frame, struct wlr_scene_tree *tree, int px, int py)
{
    struct wlr_scene_node *node;
    wl_list_for_each(node, &tree->children, link) {
        if (!node->enabled) continue;
        int x = px + node->x, y = py + node->y;
        if (node->type == WLR_SCENE_NODE_TREE) {
            struct wlr_scene_tree *child = wl_container_of(node, child, node);
            if (!collect_tree(frame, child, x, y)) return false;
        } else if (node->type == WLR_SCENE_NODE_BUFFER) {
            struct wlr_scene_buffer *b = wl_container_of(node, b, node);
            if (!collect_buffer(frame, b, x, y)) return false;
        } else return false;
    }
    return true;
}

static bool collect(struct frame *frame, struct wlr_scene_tree *tree, int x, int y)
{
    pixman_region32_init(&frame->unsupported);
    bool ok = collect_tree(frame, tree, x, y) && !pixman_region32_not_empty(&frame->unsupported);
    pixman_region32_fini(&frame->unsupported);
    return ok;
}

static bool cursor_layer(struct frame *frame, struct wlr_output *out)
{
    struct x12_sprite *sprite = x12_output_sprite(out);
    if (!x12_sprite_renderer(sprite, true)) return false;
    if (!sprite->visible) return true;
    struct x12_layer_image *layer = append(frame, sprite->x, sprite->y);
    if (!layer) return false;
    layer->pixels = sprite->image->data;
    layer->width = sprite->image->buffer.width;
    layer->height = sprite->image->buffer.height;
    layer->stride = (size_t)layer->width * 4;
    layer->format = x12_format(DRM_FORMAT_ARGB8888);
    return true;
}

bool x12_scene_capture(struct wlr_scene_output *scene, uint32_t *pixels,
                       const struct wlr_box *area, const struct wlr_box *part)
{
    if (!x12_is_virtual(scene->output)) return false;
    struct frame frame = {.clip = {part->x - area->x, part->y - area->y, part->width, part->height}};
    pixman_region32_t region;
    pixman_region32_init_rect(&region, frame.clip.x, frame.clip.y, part->width, part->height);
    bool ok = collect(&frame, &scene->scene->tree, -area->x, -area->y) &&
        x12_compose(pixels, (size_t)area->width * 4, area->width, area->height,
                    &region, frame.layers, frame.count);
    pixman_region32_fini(&region);
    free(frame.layers);
    return ok;
}

/* Compose the output orientation with the layer's existing viewport.
 * Reverse each buffer axis around the last pixel centre, not the edge. */
static void orient_frame(struct frame *frame, struct wlr_output *out)
{
    struct x12_axes axes = x12_buffer_axes(out->transform);
    for (size_t i = 0; i < frame->count; i++) {
        struct x12_layer_image *l = &frame->layers[i];
        struct wlr_box box = {l->x, l->y, l->width, l->height};
        /* Cull before reflecting distant coordinates across a buffer edge. */
        int width = axes.swap ? out->height : out->width;
        int height = axes.swap ? out->width : out->height;
        if (box.x >= width || box.y >= height || box.x <= -box.width || box.y <= -box.height) {
            l->x = -l->width;
            continue;
        }
        box = x12_buffer_box(axes, out->width, out->height, box);
        if (l->pixels || l->map) {
            if (!l->buffer_width) {
                l->buffer_width = l->width;
                l->buffer_height = l->height;
                l->sx = l->sy = .5;
                l->xx = l->yy = 1;
                l->nearest = true;
            }
            if (axes.swap) {
                double xx = l->xx, xy = l->xy;
                l->xx = l->yx;
                l->xy = l->yy;
                l->yx = xx;
                l->yy = xy;
            }
            if (axes.reverse_x) {
                l->sx += (box.width - 1) * l->xx;
                l->sy += (box.width - 1) * l->xy;
                l->xx = -l->xx;
                l->xy = -l->xy;
            }
            if (axes.reverse_y) {
                l->sx += (box.height - 1) * l->yx;
                l->sy += (box.height - 1) * l->yy;
                l->yx = -l->yx;
                l->yy = -l->yy;
            }
        }
        l->x = box.x;
        l->y = box.y;
        l->width = box.width;
        l->height = box.height;
    }
}

/* A reused page can already contain the previous cursor. Repaint its
 * current footprint before saving the background, without reporting
 * extra damage to the display or to copy_with_damage clients. */
static bool prepare_patch(struct frame *frame, struct wlr_output *out, pixman_region32_t *repaint)
{
    struct x12_copies *copies = x12_output_copies(out);
    if (wl_list_empty(&copies->clean) || !x12_output_sprite(out)->visible) return true;
    struct x12_layer_image *cursor = &frame->layers[frame->count - 1];
    struct wlr_box box = {cursor->x, cursor->y, cursor->width, cursor->height};
    struct wlr_box bounds = {0, 0, out->width, out->height};
    if (!x12_box_intersection(&box, &box, &bounds) ||
        !x12_screencopy_clip(copies, &box)) return true;
    frame->patch = (struct x12_layer_snapshot){
        .x = box.x, .y = box.y, .width = box.width, .height = box.height,
        .pixels = malloc((size_t)box.width * box.height * 4),
    };
    if (!frame->patch.pixels) return true; /* Fail the capture only. */
    cursor->snapshot = &frame->patch;
    return pixman_region32_union_rect(repaint, repaint, box.x, box.y, box.width, box.height);
}

void x12_scene_damage_all(struct wlr_scene_output *scene)
{
    struct wlr_damage_ring *ring = &scene->damage_ring;
    pixman_region32_reset(&ring->current, &(pixman_box32_t){0, 0, ring->width, ring->height});
}

/* Rotating rectangles can reorder the region's bands. Rebuild them once
 * instead of repeatedly merging the growing region for each rectangle. */
static bool set_frame_damage(struct wlr_scene_output *scene, pixman_region32_t *changed)
{
    struct wlr_output *out = scene->output;
    int count;
    const pixman_box32_t *boxes = pixman_region32_rectangles(&scene->damage_ring.current, &count);
    if (!count || out->transform == WL_OUTPUT_TRANSFORM_NORMAL) {
        /* Transfer the region into this submission. New damage raised by
         * callbacks during the commit belongs to the next frame. */
        pixman_region32_t empty = *changed;
        *changed = scene->damage_ring.current;
        scene->damage_ring.current = empty;
        return true;
    }

    struct x12_axes axes = x12_buffer_axes(out->transform);
    pixman_box32_t local[32], *mapped = local;
    if (count > 32) {
        mapped = calloc(count, sizeof(*mapped));
        if (!mapped) return false;
    }
    for (int i = 0; i < count; i++) {
        const pixman_box32_t *r = boxes + i;
        struct wlr_box b = {r->x1, r->y1, r->x2 - r->x1, r->y2 - r->y1};
        b = x12_buffer_box(axes, out->width, out->height, b);
        mapped[i] = (pixman_box32_t){b.x, b.y, b.x + b.width, b.y + b.height};
    }
    pixman_region32_fini(changed);
    bool ok = pixman_region32_init_rects(changed, mapped, count);
    if (mapped != local) free(mapped);
    if (!ok) return false;
    pixman_region32_clear(&scene->damage_ring.current);
    return true;
}

static struct x12_pixels *render_frame(struct frame *frame, struct wlr_scene_output *scene,
                                       pixman_region32_t *changed)
{
    struct wlr_output *out = scene->output;
    /* An opaque, untransformed X12 image covering the output already is
     * the final frame. A visible cursor or overlay adds another layer. */
    if (frame->count && out->transform == WL_OUTPUT_TRANSFORM_NORMAL && out->scale == 1) {
        const struct x12_layer_image *top = &frame->layers[frame->count - 1];
        const struct wlr_scene_buffer *node = top->source;
        if (node && node->buffer && !top->buffer_width && !top->offset &&
            !top->x && !top->y && top->width == out->width && top->height == out->height &&
            node->buffer->width == out->width && node->buffer->height == out->height &&
            top->format.code == DRM_FORMAT_XRGB8888) {
            struct x12_pixels *image = x12_pixels_retain_buffer(node->buffer);
            if (image) {
                x12_virtual_invalidate(out);
                return image;
            }
        }
    }
    if (out->transform != WL_OUTPUT_TRANSFORM_NORMAL)
        orient_frame(frame, out);
    pixman_region32_t damage;
    pixman_region32_init(&damage);
    struct x12_pixels *page = x12_virtual_acquire(out, changed, &damage);
    if (!page) {
        pixman_region32_fini(&damage);
        return NULL;
    }
    bool ok = prepare_patch(frame, out, &damage) &&
        x12_compose(page->data, (size_t)out->width * 4, out->width, out->height,
                    &damage, frame->layers, frame->count);
    pixman_region32_fini(&damage);
    /* Sampling callbacks may replace the output pages before commit. */
    return ok ? x12_pixels_ref(page) : NULL;
}

static bool submit_native(struct wlr_scene_output *scene)
{
    struct wlr_output *out = scene->output;
    bool swap = out->transform & 1;
    struct frame frame = {
        .output = out,
        .clip = {0, 0, swap ? out->height : out->width, swap ? out->width : out->height},
    };
    pixman_region32_t changed;
    pixman_region32_init(&changed);
    bool prepared = collect(&frame, &scene->scene->tree, -scene->x, -scene->y) &&
        cursor_layer(&frame, out) && set_frame_damage(scene, &changed);
    struct x12_pixels *page = prepared ? render_frame(&frame, scene, &changed) : NULL;
    if (page) {
        struct wlr_scene_output_sample_event sample = {.output = scene};
        for (size_t i = 0; i < frame.count; i++) {
            struct wlr_scene_buffer *node = frame.layers[i].source;
            if (node && node->primary_output == scene)
                wl_signal_emit_mutable(&node->events.output_sample, &sample);
        }
    }
    free(frame.layers);
    bool ok = false;
    if (page) {
        struct x12_copies *copies = x12_output_copies(out);
        copies->patch = &frame.patch;
        /* Both the page and its damage are borrowed for this commit. */
        const struct wlr_output_state submission = {
            .committed = WLR_OUTPUT_STATE_DAMAGE | WLR_OUTPUT_STATE_BUFFER,
            .damage = changed,
            .buffer = &page->buffer,
        };
        ok = wlr_output_commit_state(out, &submission);
        copies->patch = NULL;
        x12_pixels_unref(page);
    }
    free(frame.patch.pixels);
    if (!ok) {
        x12_virtual_invalidate(out);
        if (prepared) x12_scene_damage_all(scene);
    }
    pixman_region32_fini(&changed);
    return ok;
}

bool x12_scene_commit(struct wlr_scene_output *scene)
{
    struct wlr_output *out = scene->output;
    if (!out->needs_frame && !pixman_region32_not_empty(&scene->damage_ring.current))
        return true;
    if (x12_is_virtual(out) && submit_native(scene)) return true;

    /* Hardware scanout and non-CPU buffers still need the renderer. Keep
     * submission and recovery here, with a fresh state for each attempt. */
    struct x12_sprite *sprite = x12_output_sprite(out);
    /* Renderer pages missed the damage consumed by native frames. */
    if (!sprite->backend) x12_scene_damage_all(scene);
    if (!x12_sprite_renderer(sprite, false)) return false;
    struct wlr_output_state state;
    x12_output_state_init(&state);
    bool ok = wlr_scene_output_build_state(scene, &state, NULL) &&
              wlr_output_commit_state(out, &state);
    x12_output_state_finish(&state);
    if (!ok) x12_scene_damage_all(scene);
    return ok;
}
