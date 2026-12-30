#define _POSIX_C_SOURCE 200809L
#include "../server/server.h"
#include "../x11/server.h"
#include "fbdev.h"
#include <stdio.h>
#include <drm_fourcc.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/backend/headless.h>
#include <stdlib.h>
#include <time.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/backend/session.h>
#include <wlr/backend/wayland.h>
#include <wlr/backend/x11.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/util/log.h>

struct x12_output {
    struct x12_server *server;
    struct wlr_scene_output *scene;
    struct wlr_output_mode *virtual_modes;
    struct wlr_box workarea;
    bool workarea_valid;
    int timer_fd;
    struct wl_event_source *clock;
    uint64_t deadline;
    struct wl_listener frame, request_state, destroy, session_active;
};

/* A popup belongs to the output containing its anchor, not the bounding
 * rectangle of a multi-monitor layout (which may contain gaps). */
struct wlr_box x12_popup_bounds(struct x12_server *server, double x, double y)
{
    struct wlr_box bounds = {0};
    struct wlr_output_layout *layout = server->layout;
    if (wl_list_empty(&layout->outputs)) return bounds;
    wlr_output_layout_closest_point(layout, NULL, x, y, &x, &y);
    struct wlr_output *output = wlr_output_layout_output_at(layout, x, y);
    if (output) wlr_output_layout_get_box(layout, output, &bounds);
    return bounds;
}

void x12_fit_popup(struct wlr_box *box, const struct wlr_box *bounds)
{
    if (wlr_box_empty(bounds)) return;
    int right = bounds->x + bounds->width - box->width;
    int bottom = bounds->y + bounds->height - box->height;
    if (box->x > right) box->x = right;
    if (box->y > bottom) box->y = bottom;
    if (box->x < bounds->x) box->x = bounds->x;
    if (box->y < bounds->y) box->y = bounds->y;
}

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

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

/* Software outputs have no page-flip clock. The headless backend schedules
 * relative to the end of a commit, which adds render time to every period.
 * Use absolute deadlines while frames are pending, including direct Vulkan
 * output. Real DRM and nested displays keep their own presentation clocks. */
static int frame_deadline(int fd, uint32_t mask, void *data)
{
    (void)mask;
    struct x12_output *view = data;
    uint64_t ticks;
    if (read(fd, &ticks, sizeof(ticks)) == sizeof(ticks) && view->deadline)
        wlr_output_send_frame(view->scene->output);
    return 0;
}

static void schedule_deadline(struct x12_output *view, uint64_t start)
{
    struct wlr_output *output = view->scene->output;
    if (!view->clock || output->refresh <= 0 || !output->frame_pending) {
        view->deadline = 0;
        return;
    }
    uint64_t interval = 1000000000000ULL / output->refresh;
    uint64_t next = (view->deadline ? view->deadline : start) + interval;
    uint64_t now = monotonic_ns();
    if (next <= now) next += ((now - next) / interval + 1) * interval;
    struct itimerspec timer = {
        .it_value = {next / 1000000000, next % 1000000000},
    };
    view->deadline = timerfd_settime(view->timer_fd, TFD_TIMER_ABSTIME, &timer, NULL) == 0 ?
        next : 0;
}

static void frame(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_output *output = wl_container_of(listener, output, frame);
    if (output->server->session && !output->server->session->active) {
        output->deadline = 0;
        return;
    }
    uint64_t start = output->clock ? monotonic_ns() : 0;
    /* A backend tick may precede the absolute deadline. The timer will
     * deliver that frame, so never submit twice for the same period. */
    if (start < output->deadline)
        return;
    if (output->server->x11)
        x12_x11_flush_pixels(output->server->x11);
    if (output->server->screen_saver)
        wlr_scene_node_raise_to_top(&output->server->screen_saver->node);
    if (wlr_scene_output_commit(output->scene, NULL)) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        wlr_scene_output_send_frame_done(output->scene, &now);
    }
    schedule_deadline(output, start);
}

static void request_state(struct wl_listener *listener, void *data)
{
    (void)listener;
    struct wlr_output_event_request_state *event = data;
    wlr_output_commit_state(event->output, event->state);
}

/* Root-window reads exclude the pointer even on software-only outputs.
 * Build a separate frame without committing it to the display. */
static bool capture_frame(struct x12_output *view, struct wlr_output_state *state)
{
    struct wlr_output *output = view->scene->output;
    struct wl_list cursors;
    wl_list_init(&cursors);
    wl_list_insert_list(&cursors, &output->cursors);
    wl_list_init(&output->cursors);
    wlr_output_lock_attach_render(output, true);
    wlr_damage_ring_add_whole(&view->scene->damage_ring);
    bool ok = wlr_scene_output_build_state(view->scene, state, NULL);
    wlr_output_lock_attach_render(output, false);
    wl_list_insert_list(&output->cursors, &cursors);
    /* The capture consumed scene damage. Repaint the visible frame normally. */
    x12_output_repaint(output);
    return ok && state->buffer;
}

uint32_t *x12_output_capture(struct x12_server *server, struct wlr_box area)
{
    x12_x11_flush_pixels(server->x11);
    uint32_t *pixels = calloc((size_t)area.width * area.height, sizeof(*pixels));
    if (!pixels)
        return NULL;
    struct wlr_output_layout_output *entry;
    wl_list_for_each(entry, &server->layout->outputs, link) {
        struct x12_output *view = entry->output->data;
        if (!view || !entry->output->enabled)
            continue;
        struct wlr_box bounds = {entry->x, entry->y, entry->output->width, entry->output->height};
        struct wlr_box part;
        if (!wlr_box_intersection(&part, &area, &bounds))
            continue;
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        struct wlr_texture *texture = capture_frame(view, &state) ?
            wlr_texture_from_buffer(server->renderer, state.buffer) : NULL;
        wlr_output_state_finish(&state);
        if (!texture || !wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options){
                .data = pixels, .format = DRM_FORMAT_XRGB8888, .stride = area.width * 4,
                .dst_x = part.x - area.x, .dst_y = part.y - area.y,
                .src_box = {part.x - bounds.x, part.y - bounds.y, part.width, part.height},
            })) {
            if (texture)
                wlr_texture_destroy(texture);
            free(pixels);
            return NULL;
        }
        wlr_texture_destroy(texture);
    }
    return pixels;
}

static void output_modes(struct x12_server *server, struct wlr_output *output,
                         struct x12_modes *modes)
{
    *modes = (struct x12_modes){.name = "X12-1"};
    if (!output)
        return;
    if (server->direct && x12_fbdev_modes(server->direct)->count) {
        *modes = *x12_fbdev_modes(server->direct);
        return;
    }
    if (!wl_list_empty(&output->modes)) {
        if (!wlr_output_is_headless(output))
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

/* The headless backend only accepts custom timings. Advertise the same
 * selectable modes as RandR, including the real display modes on Vulkan. */
static bool init_virtual_modes(struct x12_output *view, struct wlr_output *out)
{
    if (!wlr_output_is_headless(out) || !wl_list_empty(&out->modes)) return true;
    struct x12_modes modes;
    output_modes(view->server, out, &modes);
    if (!modes.count) return true;
    view->virtual_modes = calloc(modes.count, sizeof(*view->virtual_modes));
    if (!view->virtual_modes) return false;
    for (unsigned i = 0; i < modes.count; i++) {
        struct wlr_output_mode *mode = &view->virtual_modes[i];
        mode->width = modes.items[i].width;
        mode->height = modes.items[i].height;
        mode->refresh = modes.items[i].refresh;
        mode->preferred = i == modes.preferred;
        wl_list_insert(out->modes.prev, &mode->link);
    }
    return true;
}

static void finish_virtual_modes(struct x12_output *view, struct wlr_output *out)
{
    if (!view->virtual_modes) return;
    wl_list_init(&out->modes);
    free(view->virtual_modes);
}

static void destroy(struct wl_listener *listener, void *data)
{
    struct wlr_output *wlr_output = data;
    struct x12_output *output = wl_container_of(listener, output, destroy);
    if (output->clock) {
        wl_event_source_remove(output->clock);
        close(output->timer_fd);
    }
    finish_virtual_modes(output, wlr_output);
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
    if (!init_virtual_modes(view, output)) {
        free(view);
        goto fail;
    }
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
        finish_virtual_modes(view, output);
        free(view);
        goto fail;
    }
    wlr_scene_output_layout_add_output(server->scene_layout, layout, view->scene);
    if (wlr_output_is_headless(output)) {
        view->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        if (view->timer_fd >= 0) {
            view->clock = wl_event_loop_add_fd(wl_display_get_event_loop(server->display),
                view->timer_fd, WL_EVENT_READABLE, frame_deadline, view);
            if (!view->clock) close(view->timer_fd);
        }
    }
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

static void publish_outputs(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, layout_changed);
    struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();
    if (!config) return;
    struct wlr_output_layout_output *entry;
    wl_list_for_each(entry, &server->layout->outputs, link) {
        struct wlr_output_configuration_head_v1 *head =
            wlr_output_configuration_head_v1_create(config, entry->output);
        if (!head) {
            wlr_output_configuration_v1_destroy(config);
            return;
        }
        head->state.x = entry->x;
        head->state.y = entry->y;
        struct x12_output *view = entry->output->data;
        if (view && view->virtual_modes) {
            struct wlr_output *out = entry->output;
            int refresh = out->refresh > 0 ? out->refresh : 60000;
            struct wlr_output_mode *mode;
            wl_list_for_each(mode, &out->modes, link) {
                if (mode->width == out->width && mode->height == out->height &&
                    mode->refresh == refresh) {
                    head->state.mode = mode;
                    break;
                }
            }
            if (!head->state.mode) head->state.mode = wlr_output_preferred_mode(out);
        }
    }
    wlr_output_manager_v1_set_configuration(server->output_manager, config);
}

static bool configure_outputs(struct x12_server *server,
                              struct wlr_output_configuration_v1 *config, bool apply)
{
    if ((server->session && !server->session->active) || wl_list_empty(&config->heads) ||
        wl_list_length(&config->heads) != wl_list_length(&server->layout->outputs))
        return false;

    struct wlr_output_configuration_head_v1 *head;
    wl_list_for_each(head, &config->heads, link) {
        struct wlr_output_head_v1_state *s = &head->state;
        struct wlr_output *out = s->output;
        if (!s->enabled || !wlr_output_layout_get(server->layout, out) ||
            !(s->scale >= 0.25f && s->scale <= 8.0f)) return false;
        /* Physical framebuffer timings must follow the same scanout and
         * rollback path as RandR. The selected mode belongs to this head. */
        if (server->direct) {
            if (!s->mode || s->transform != out->transform || s->scale != out->scale ||
                s->adaptive_sync_enabled || s->x || s->y) return false;
            struct x12_mode mode = {s->mode->width, s->mode->height, s->mode->refresh};
            bool current = s->mode->width == out->width && s->mode->height == out->height &&
                s->mode->refresh == (out->refresh > 0 ? out->refresh : 60000);
            return !apply || current || x12_output_set_mode(server, mode);
        }
        struct x12_output *view = out->data;
        if (view && view->virtual_modes) {
            if (!s->mode) return false;
            s->custom_mode.width = s->mode->width;
            s->custom_mode.height = s->mode->height;
            s->custom_mode.refresh = s->mode->refresh;
            s->mode = NULL;
        }
        if (!s->mode && (s->custom_mode.width <= 0 || s->custom_mode.height <= 0 ||
            s->custom_mode.width > 16384 || s->custom_mode.height > 16384 ||
            (int64_t)s->custom_mode.width * s->custom_mode.height > 64 * 1024 * 1024 ||
            s->custom_mode.refresh < 0 || s->custom_mode.refresh > 1000000)) return false;
    }

    size_t count = 0;
    struct wlr_backend_output_state *states = wlr_output_configuration_v1_build_state(config, &count);
    if (!states) return false;
    bool ok = wlr_backend_test(server->backend, states, count);
    if (ok && apply) ok = wlr_backend_commit(server->backend, states, count);
    for (size_t i = 0; i < count; i++) wlr_output_state_finish(&states[i].base);
    free(states);
    if (ok && apply) {
        wl_list_for_each(head, &config->heads, link) {
            struct wlr_output_head_v1_state *s = &head->state;
            wlr_output_layout_add(server->layout, s->output, s->x, s->y);
            x12_output_repaint(s->output);
        }
    }
    return ok;
}

static void output_configuration(struct x12_server *server,
                                 struct wlr_output_configuration_v1 *config, bool apply)
{
    if (configure_outputs(server, config, apply))
        wlr_output_configuration_v1_send_succeeded(config);
    else
        wlr_output_configuration_v1_send_failed(config);
    wlr_output_configuration_v1_destroy(config);
    if (apply) publish_outputs(&server->layout_changed, NULL);
}

static void test_outputs(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, test_outputs);
    output_configuration(server, data, false);
}

static void apply_outputs(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, apply_outputs);
    output_configuration(server, data, true);
}

bool x12_output_init(struct x12_server *server)
{
    if (!wlr_screencopy_manager_v1_create(server->display))
        return false;
    server->layout = wlr_output_layout_create(server->display);
    server->scene = wlr_scene_create();
    if (!server->layout || !server->scene ||
        !wlr_xdg_output_manager_v1_create(server->display, server->layout))
        return false;
    server->scene_layout =
        wlr_scene_attach_output_layout(server->scene, server->layout);
    if (!server->scene_layout || !wlr_presentation_create(server->display, server->backend))
        return false;
    server->output_manager = wlr_output_manager_v1_create(server->display);
    if (!server->output_manager) return false;
    server->layout_changed.notify = publish_outputs;
    server->test_outputs.notify = test_outputs;
    server->apply_outputs.notify = apply_outputs;
    wl_signal_add(&server->layout->events.change, &server->layout_changed);
    wl_signal_add(&server->output_manager->events.test, &server->test_outputs);
    wl_signal_add(&server->output_manager->events.apply, &server->apply_outputs);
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
    output_modes(server, single_output(server), modes);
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
