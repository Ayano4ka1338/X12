#define _POSIX_C_SOURCE 200809L
#include "presentation.h"
#include "surface.h"
#include "../server/server.h"
#include "presentation-server.h"
#include <stdlib.h>
#include <time.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

/* A request belongs to a surface commit until that commit is included in
 * an output frame. From then on only the output sequence determines its fate. */
struct feedback {
    struct wl_resource *resource;
    struct x12_server *server;
    struct wl_list link;
    uint32_t sequence;
};

struct surface_timing {
    struct wl_listener commit, destroy;
    struct wl_list pending, current;
};

static void feedback_destroy(struct wl_resource *resource)
{
    struct feedback *f = wl_resource_get_user_data(resource);
    f->server->presentation_requests--;
    wl_list_remove(&f->link);
    free(f);
}

static void discard(struct wl_list *list)
{
    struct feedback *f, *tmp;
    wl_list_for_each_safe(f, tmp, list, link) {
        wp_presentation_feedback_send_discarded(f->resource);
        wl_resource_destroy(f->resource);
    }
}

/* A synchronized child can have several commits waiting for its parent.
 * Only feedback for the state actually applied can reach the output. */
static void surface_committed(struct wl_listener *listener, void *data)
{
    struct surface_timing *t = wl_container_of(listener, t, commit);
    struct wlr_surface *surface = data;
    discard(&t->current);
    struct feedback *f, *tmp;
    wl_list_for_each_safe(f, tmp, &t->pending, link) {
        if (!x12_surface_update_due(f->sequence, surface->current.seq)) break;
        if (f->sequence != surface->current.seq) {
            wp_presentation_feedback_send_discarded(f->resource);
            wl_resource_destroy(f->resource);
            continue;
        }
        wl_list_remove(&f->link);
        wl_list_insert(t->current.prev, &f->link);
    }
}

static void surface_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct surface_timing *t = wl_container_of(listener, t, destroy);
    wl_list_remove(&t->destroy.link);
    wl_list_remove(&t->commit.link);
    discard(&t->pending);
    discard(&t->current);
    free(t);
}

static struct surface_timing *lookup(struct wlr_surface *surface)
{
    struct wl_listener *listener = wl_signal_get(&surface->events.destroy, surface_destroy);
    struct surface_timing *t;
    return listener ? wl_container_of(listener, t, destroy) : NULL;
}

static void request_feedback(struct wl_client *client, struct wl_resource *manager,
                             struct wl_resource *target, uint32_t id)
{
    struct wlr_surface *surface = wl_resource_get_user_data(target);
    struct surface_timing *t = lookup(surface);
    if (!t) {
        t = calloc(1, sizeof(*t));
        if (!t) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_list_init(&t->pending);
        wl_list_init(&t->current);
        t->commit.notify = surface_committed;
        wl_signal_add(&surface->events.commit, &t->commit);
        t->destroy.notify = surface_destroy;
        wl_signal_add(&surface->events.destroy, &t->destroy);
    }
    struct feedback *f = calloc(1, sizeof(*f));
    if (f) f->resource = wl_resource_create(client, &wp_presentation_feedback_interface,
                                             wl_resource_get_version(manager), id);
    if (!f || !f->resource) {
        free(f);
        wl_client_post_no_memory(client);
        return;
    }
    f->sequence = surface->pending.seq;
    f->server = wl_resource_get_user_data(manager);
    f->server->presentation_requests++;
    wl_list_insert(t->pending.prev, &f->link);
    wl_resource_set_implementation(f->resource, NULL, f, feedback_destroy);
}

static void release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static void bind_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct wp_presentation_interface impl = {
        .destroy = release, .feedback = request_feedback,
    };
    struct wl_resource *res = wl_resource_create(client, &wp_presentation_interface, version, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &impl, data, NULL);
    wp_presentation_send_clock_id(res, CLOCK_MONOTONIC);
}

bool x12_presentation_init(struct x12_server *server)
{
    return wl_global_create(server->display, &wp_presentation_interface,
                            wp_presentation_interface.version, server, bind_manager) != NULL;
}

struct frame {
    struct x12_presentation *timing;
    struct wlr_scene_output *scene;
    struct timespec now;
    uint32_t msec;
};

static void submit(struct frame *frame, struct wlr_surface *surface)
{
    struct surface_timing *t = lookup(surface);
    if (!t || wl_list_empty(&t->current)) return;
    struct feedback *f;
    wl_list_for_each(f, &t->current, link)
        f->sequence = frame->scene->output->commit_seq;
    wl_list_insert_list(frame->timing->submitted.prev, &t->current);
    wl_list_init(&t->current);
}

/* Only committed callbacks belong to this frame. Pending and synchronized
 * child commits keep their own lists until the compositor applies them. */
static void finish_surface(struct frame *frame, struct wlr_surface *surface)
{
    if (frame->timing) submit(frame, surface);
    struct wl_resource *callback, *next;
    wl_resource_for_each_safe(callback, next, &surface->current.frame_callback_list) {
        wl_callback_send_done(callback, frame->msec);
        wl_resource_destroy(callback);
    }
}

/* The primary output already accounts for visibility and output overlap.
 * Traverse in paint order, skipping entire hidden subtrees. */
static void finish_tree(struct frame *frame, struct wlr_scene_tree *tree)
{
    struct wlr_scene_node *node, *next;
    wl_list_for_each_safe(node, next, &tree->children, link) {
        if (!node->enabled) continue;
        if (node->type == WLR_SCENE_NODE_TREE) {
            struct wlr_scene_tree *child = wl_container_of(node, child, node);
            finish_tree(frame, child);
            continue;
        }
        if (node->type != WLR_SCENE_NODE_BUFFER) continue;
        struct wlr_scene_buffer *buffer = wl_container_of(node, buffer, node);
        if (buffer->primary_output != frame->scene) continue;
        struct wlr_scene_surface *view = wlr_scene_surface_try_from_buffer(buffer);
        if (view) finish_surface(frame, view->surface);
        else if (!wl_list_empty(&buffer->events.frame_done.listener_list))
            wl_signal_emit_mutable(&buffer->events.frame_done, &frame->now);
    }
}

void x12_presentation_frame(struct x12_presentation *timing, struct wlr_scene_output *scene,
                            struct wlr_surface *cursor, bool submitted)
{
    /* Frame callbacks permit drawing again even if there was no new buffer.
     * Only a real submission can consume presentation requests. */
    struct frame frame = {.timing = submitted ? timing : NULL, .scene = scene};
    clock_gettime(CLOCK_MONOTONIC, &frame.now);
    frame.msec = (uint64_t)frame.now.tv_sec * 1000 + frame.now.tv_nsec / 1000000;
    finish_tree(&frame, &scene->scene->tree);
    if (cursor) finish_surface(&frame, cursor);
}

void x12_presentation_complete(struct x12_presentation *timing, uint32_t sequence,
                               const struct timespec *when, uint32_t refresh,
                               uint64_t counter, uint32_t flags)
{
    struct feedback *f, *tmp;
    wl_list_for_each_safe(f, tmp, &timing->submitted, link) {
        if (f->sequence != sequence) continue;
        struct wl_resource *res = f->resource;
        if (!when) {
            wp_presentation_feedback_send_discarded(res);
        } else {
            struct wl_resource *output;
            wl_resource_for_each(output, &timing->output->resources)
                if (wl_resource_get_client(output) == wl_resource_get_client(res))
                    wp_presentation_feedback_send_sync_output(res, output);
            uint64_t sec = when->tv_sec;
            bool variable = timing->output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED;
            uint32_t interval = variable && wl_resource_get_version(res) == 1 ? 0 : refresh;
            wp_presentation_feedback_send_presented(res, sec >> 32, (uint32_t)sec,
                when->tv_nsec, interval, counter >> 32, (uint32_t)counter, flags);
        }
        wl_resource_destroy(res);
    }
}

static void presented(struct wl_listener *listener, void *data)
{
    struct x12_presentation *timing = wl_container_of(listener, timing, present);
    const struct wlr_output_event_present *event = data;
    uint32_t flags = event->flags & (WLR_OUTPUT_PRESENT_VSYNC |
        WLR_OUTPUT_PRESENT_HW_CLOCK | WLR_OUTPUT_PRESENT_HW_COMPLETION);
    x12_presentation_complete(timing, event->commit_seq, event->presented ? event->when : NULL,
                               event->refresh > 0 ? event->refresh : 0, event->seq, flags);
}

void x12_presentation_attach(struct x12_presentation *timing, struct wlr_output *output)
{
    timing->output = output;
    wl_list_init(&timing->submitted);
    timing->present.notify = presented;
    wl_signal_add(&output->events.present, &timing->present);
}

void x12_presentation_finish(struct x12_presentation *timing)
{
    wl_list_remove(&timing->present.link);
    discard(&timing->submitted);
}
