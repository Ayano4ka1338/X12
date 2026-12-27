#define _POSIX_C_SOURCE 200809L
#include "../server/server.h"
#include "fbdev.h"
#include <stdio.h>
#include <wlr/backend/headless.h>
#include <stdlib.h>
#include <time.h>
#include <wlr/backend/session.h>
#include <wlr/backend/wayland.h>
#include <wlr/backend/x11.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/util/log.h>

struct x12_output {
    struct x12_server *server;
    struct wlr_scene_output *scene;
    struct wlr_box workarea;
    bool workarea_valid;
    struct wl_listener frame, request_state, destroy, session_active;
};

void x12_output_get_workarea(struct x12_server *server, struct wlr_output *output,
                             struct wlr_box *box)
{
    struct x12_output *view = output ? output->data : NULL;
    if (view && view->workarea_valid)
        *box = view->workarea;
    else
        wlr_output_layout_get_box(server->layout, output, box);
}

void x12_output_set_workarea(struct wlr_output *output, const struct wlr_box *box)
{
    struct x12_output *view = output->data;
    if (!view)
        return;
    if (view->workarea_valid && view->workarea.x == box->x && view->workarea.y == box->y &&
        view->workarea.width == box->width && view->workarea.height == box->height)
        return;
    view->workarea = *box;
    view->workarea_valid = true;
    wl_signal_emit_mutable(&view->server->workarea_changed, output);
}

bool x12_screen_saver_set(struct x12_server *server, bool active)
{
    if (active == (server->screen_saver != NULL))
        return true;
    if (!active) {
        wlr_scene_node_destroy(&server->screen_saver->node);
        server->screen_saver = NULL;
        return true;
    }
    struct wlr_box box;
    wlr_output_layout_get_box(server->layout, NULL, &box);
    const float black[4] = {0, 0, 0, 1};
    server->screen_saver = wlr_scene_rect_create(&server->scene->tree,
        box.width, box.height, black);
    if (!server->screen_saver)
        return false;
    wlr_scene_node_set_position(&server->screen_saver->node, box.x, box.y);
    return true;
}

void x12_output_repaint(struct wlr_output *output)
{
    struct x12_output *view = output->data;
    if (view)
        wlr_damage_ring_add_whole(&view->scene->damage_ring);
    wlr_output_schedule_frame(output);
}

static void session_active(struct wl_listener *listener, void *data)
{
    struct x12_output *output = wl_container_of(listener, output, session_active);
    (void)data;
    if (output->server->session->active)
        x12_output_repaint(output->scene->output);
}

static void frame(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_output *output = wl_container_of(listener, output, frame);
    if (output->server->session && !output->server->session->active)
        return;
    if (output->server->screen_saver)
        wlr_scene_node_raise_to_top(&output->server->screen_saver->node);
    if (wlr_scene_output_commit(output->scene, NULL)) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        wlr_scene_output_send_frame_done(output->scene, &now);
    }
}

static void request_state(struct wl_listener *listener, void *data)
{
    (void)listener;
    struct wlr_output_event_request_state *event = data;
    wlr_output_commit_state(event->output, event->state);
}

static void destroy(struct wl_listener *listener, void *data)
{
    struct wlr_output *wlr_output = data;
    struct x12_output *output = wl_container_of(listener, output, destroy);
    wlr_output->data = NULL;
    wl_list_remove(&output->session_active.link);
    wl_list_remove(&output->frame.link);
    wl_list_remove(&output->request_state.link);
    wl_list_remove(&output->destroy.link);
    if (--output->server->output_count == 0 && !output->server->session)
        wl_display_terminate(output->server->display);
    free(output);
}

static void new_output(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, new_output);
    struct wlr_output *output = data;
    if (wlr_output_is_wl(output)) {
        wlr_wl_output_set_title(output, "X12");
        wlr_wl_output_set_app_id(output, "x12");
    } else if (wlr_output_is_x11(output)) {
        wlr_x11_output_set_title(output, "X12");
    }
    if (!wlr_output_init_render(output, server->allocator, server->renderer))
        goto fail;

    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    struct wlr_output_mode *mode = wlr_output_preferred_mode(output);
    if (mode)
        wlr_output_state_set_mode(&state, mode);
    bool enabled = wlr_output_commit_state(output, &state);
    if (!enabled && server->session && mode) {
        struct wlr_output_mode *fallback;
        wl_list_for_each(fallback, &output->modes, link) {
            if (fallback == mode)
                continue;
            wlr_output_state_set_mode(&state, fallback);
            if (wlr_output_commit_state(output, &state)) {
                enabled = true;
                break;
            }
        }
    }
    wlr_output_state_finish(&state);
    if (!enabled)
        goto fail;

    struct x12_output *view = calloc(1, sizeof(*view));
    if (!view)
        goto fail;
    view->server = server;
    output->data = view;
    view->scene = wlr_scene_output_create(server->scene, output);
    struct wlr_output_layout_output *layout =
        wlr_output_layout_add_auto(server->layout, output);
    if (!view->scene || !layout) {
        if (view->scene)
            wlr_scene_output_destroy(view->scene);
        if (layout)
            wlr_output_layout_remove(server->layout, output);
        output->data = NULL;
        free(view);
        goto fail;
    }
    wlr_scene_output_layout_add_output(server->scene_layout, layout, view->scene);
    view->frame.notify = frame;
    view->request_state.notify = request_state;
    view->destroy.notify = destroy;
    wl_signal_add(&output->events.frame, &view->frame);
    wl_signal_add(&output->events.request_state, &view->request_state);
    wl_signal_add(&output->events.destroy, &view->destroy);
    wl_list_init(&view->session_active.link);
    if (server->session) {
        view->session_active.notify = session_active;
        wl_signal_add(&server->session->events.active, &view->session_active);
    }
    server->output_count++;
    wlr_log(WLR_INFO, "Output %s enabled at %dx%d (%.3f Hz)",
            output->name, output->width, output->height, output->refresh / 1000.0);
    return;

fail:
    wlr_log(WLR_ERROR, "Could not initialize output %s", output->name);
}

bool x12_output_init(struct x12_server *server)
{
    server->layout = wlr_output_layout_create(server->display);
    server->scene = wlr_scene_create();
    if (!server->layout || !server->scene)
        return false;
    server->scene_layout =
        wlr_scene_attach_output_layout(server->scene, server->layout);
    if (!server->scene_layout || !wlr_presentation_create(server->display, server->backend))
        return false;
    server->new_output.notify = new_output;
    wl_signal_add(&server->backend->events.new_output, &server->new_output);
    return true;
}

static struct wlr_output *single_output(struct x12_server *server)
{
    if (wl_list_length(&server->layout->outputs) != 1)
        return NULL;
    struct wlr_output_layout_output *entry =
        wl_container_of(server->layout->outputs.next, entry, link);
    return entry->output;
}

void x12_output_modes(struct x12_server *server, struct x12_modes *modes)
{
    *modes = (struct x12_modes){.name = "X12-1"};
    struct wlr_output *output = single_output(server);
    if (!output)
        return;
    if (server->direct && x12_fbdev_modes(server->direct)->count) {
        *modes = *x12_fbdev_modes(server->direct);
        return;
    }
    if (!wl_list_empty(&output->modes)) {
        snprintf(modes->name, sizeof(modes->name), "%s", output->name);
        struct wlr_output_mode *mode;
        wl_list_for_each(mode, &output->modes, link) {
            unsigned index = x12_mode_add(modes, (struct x12_mode){
                mode->width, mode->height, mode->refresh});
            if (index < X12_MODE_LIMIT && mode->preferred)
                modes->preferred = index;
        }
    } else if (!server->direct && wlr_output_is_headless(output)) {
        static const unsigned sizes[][2] = {{1024,768}, {1280,720}, {1600,900},
                                            {1920,1080}, {2560,1440}, {3840,2160}};
        static const unsigned rates[] = {60, 75, 120, 144, 165, 200, 240, 300};
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
            for (size_t j = 0; j < sizeof(rates) / sizeof(rates[0]); j++)
                x12_mode_add(modes, (struct x12_mode){sizes[i][0], sizes[i][1], rates[j] * 1000});
    }
    unsigned current = x12_mode_add(modes, (struct x12_mode){output->width, output->height,
                                    output->refresh > 0 ? output->refresh : 60000});
    if (current < X12_MODE_LIMIT)
        modes->current = current;
}

bool x12_output_set_mode(struct x12_server *server, struct x12_mode mode)
{
    struct wlr_output *output = single_output(server);
    if (!output || (server->session && !server->session->active))
        return false;
    if (server->direct)
        return x12_fbdev_set_mode(server->direct, mode);

    struct wlr_output_state state;
    wlr_output_state_init(&state);
    if (wlr_output_is_headless(output)) {
        wlr_output_state_set_custom_mode(&state, mode.width, mode.height, mode.refresh);
    } else {
        struct wlr_output_mode *candidate;
        wl_list_for_each(candidate, &output->modes, link) {
            struct x12_mode native = {candidate->width, candidate->height, candidate->refresh};
            if (x12_mode_equal(mode, native)) {
                wlr_output_state_set_mode(&state, candidate);
                break;
            }
        }
    }
    bool ok = (state.committed & WLR_OUTPUT_STATE_MODE) && wlr_output_commit_state(output, &state);
    wlr_output_state_finish(&state);
    if (ok)
        x12_output_repaint(output);
    return ok;
}
