#define _POSIX_C_SOURCE 200809L
#include "frame.h"
#include "../core/geometry.h"
#include "../server/server.h"
#include "../x11/server.h"
#include "fbdev.h"
#include <stdio.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include "screencopy.h"
#include "virtual.h"
#include "scene.h"
#include <stdlib.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/backend/session.h>
#include <wlr/backend/interface.h>
#include "../output/parent.h"
#include <wlr/types/wlr_output.h>
#include "management.h"
#include "../wayland/presentation.h"
#include <wlr/util/log.h>

struct x12_output {
    struct x12_server *server;
    struct wlr_scene_output *scene;
    struct x12_monitor monitor;
    struct x12_sprite sprite;
    struct x12_copies copies;
    struct x12_presentation timing;
    struct wlr_output_mode *virtual_modes;
    struct wlr_box workarea;
    bool workarea_valid;
    struct wl_listener frame, request_state, destroy, session_active;
};

struct x12_sprite *x12_output_sprite(struct wlr_output *output)
{
    struct x12_output *view = output->data;
    return view ? &view->sprite : NULL;
}

struct x12_copies *x12_output_copies(struct wlr_output *output)
{
    struct x12_output *view = output->data;
    return &view->copies;
}

/* A popup belongs to the output containing its anchor, not the bounding
 * rectangle of a multi-monitor layout (which may contain gaps). */
struct wlr_box x12_popup_bounds(struct x12_server *server, double x, double y)
{
    struct wlr_box bounds = {0};
    struct wlr_output *output = x12_layout_project(&server->layout, &x, &y);
    if (output) x12_layout_box(&server->layout, output, &bounds);
    return bounds;
}

void x12_fit_popup(struct wlr_box *box, const struct wlr_box *bounds)
{
    if (x12_box_empty(bounds)) return;
    int64_t right = (int64_t)bounds->x + bounds->width - box->width;
    int64_t bottom = (int64_t)bounds->y + bounds->height - box->height;
    if (right < bounds->x) right = bounds->x;
    if (bottom < bounds->y) bottom = bounds->y;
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
        x12_layout_box(&server->layout, output, box);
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
    x12_layout_box(&server->layout, NULL, &box);
    server->screen_saver = x12_scene_fill(&server->scene->tree,
        box.width, box.height, 0xff000000u);
    if (!server->screen_saver)
        return false;
    wlr_scene_node_set_position(&server->screen_saver->node, box.x, box.y);
    return true;
}

void x12_output_repaint(struct wlr_output *output)
{
    struct x12_output *view = output->data;
    if (view)
        x12_scene_damage_all(view->scene);
    x12_output_schedule_frame(output);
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
    if (output->server->session && !output->server->session->active) {
        return;
    }
    x12_fbdev_recycle(output->server->direct);
    bool deferred = output->server->x11 && x12_x11_flush_pixels(output->server->x11, true);
    if (output->server->screen_saver)
        x12_scene_stack(&output->server->screen_saver->node, NULL, X12_ABOVE);
    uint32_t previous = output->scene->output->commit_seq;
    if (x12_scene_commit(output->scene))
        x12_presentation_frame(&output->timing, output->scene,
            output->sprite.visible ? output->server->cursor_surface : NULL,
            output->server->presentation_requests && previous != output->scene->output->commit_seq);
    if (deferred) x12_output_schedule_frame(output->scene->output);
}

static void request_state(struct wl_listener *listener, void *data)
{
    (void)listener;
    struct wlr_output_event_request_state *event = data;
    wlr_output_commit_state(event->output, event->state);
}

/* Root-window reads exclude the pointer even on software-only outputs.
 * Build a separate frame without committing it to the display. */
bool x12_capture_clean_frame(struct wlr_output *output, struct wlr_output_state *state)
{
    struct x12_output *view = output->data;
    struct wl_list cursors;
    wl_list_init(&cursors);
    wl_list_insert_list(&cursors, &output->cursors);
    wl_list_init(&output->cursors);
    x12_output_require_composition(output);
    x12_scene_damage_all(view->scene);
    bool ok = wlr_scene_output_build_state(view->scene, state, NULL);
    x12_output_release_composition(output);
    wl_list_insert_list(&output->cursors, &cursors);
    /* The capture consumed scene damage. Repaint the visible frame normally. */
    x12_output_repaint(output);
    return ok && state->buffer;
}

/* A fallback buffer is in scanout order. Read only the requested portion
 * and put it back in the logical orientation used by X11 root images. */
static bool read_capture(struct wlr_buffer *buffer, struct wlr_output *out,
                         uint32_t *pixels, struct wlr_box area, struct wlr_box part,
                         struct wlr_box bounds)
{
    struct wlr_box src = {part.x - bounds.x, part.y - bounds.y, part.width, part.height};
    int dx = part.x - area.x, dy = part.y - area.y;
    if (out->transform == WL_OUTPUT_TRANSFORM_NORMAL && out->scale == 1)
        return x12_read_frame(out->renderer, buffer, &src,
                              pixels + (size_t)dy * area.width + dx, (size_t)area.width * 4);

    struct x12_axes axes = x12_buffer_axes(out->transform);
    int width = axes.swap ? out->height : out->width;
    int height = axes.swap ? out->width : out->height;
    /* Include every source pixel sampled by the logical pixel centres,
     * even if a one-pixel request is smaller than one scanout pixel. */
    int left = (src.x + .5) * out->scale, top = (src.y + .5) * out->scale;
    int right = (src.x + src.width - .5) * out->scale;
    int bottom = (src.y + src.height - .5) * out->scale;
    if (right >= width || bottom >= height) return false;
    struct wlr_box sample = {left, top, right - left + 1, bottom - top + 1};
    sample = x12_buffer_box(axes, out->width, out->height, sample);
    uint32_t *raw = malloc((size_t)sample.width * sample.height * 4);
    if (!raw) return false;
    bool ok = x12_read_frame(out->renderer, buffer, &sample, raw, (size_t)sample.width * 4);
    for (int y = 0; ok && y < part.height; y++) {
        uint32_t *row = pixels + (size_t)(dy + y) * area.width + dx;
        int sy = (int)((src.y + y + .5) * out->scale) - top;
        for (int x = 0; x < part.width; x++) {
            int sx = (int)((src.x + x + .5) * out->scale) - left;
            int u = axes.swap ? sy : sx, v = axes.swap ? sx : sy;
            if (axes.reverse_x) u = sample.width - 1 - u;
            if (axes.reverse_y) v = sample.height - 1 - v;
            row[x] = raw[(size_t)v * sample.width + u];
        }
    }
    free(raw);
    return ok;
}

uint32_t *x12_output_capture(struct x12_server *server, struct wlr_box area)
{
    x12_x11_flush_pixels(server->x11, false);
    uint32_t *pixels = calloc((size_t)area.width * area.height, sizeof(*pixels));
    if (!pixels)
        return NULL;
    struct x12_monitor *entry;
    wl_list_for_each(entry, &server->layout.outputs, link) {
        struct x12_output *view = entry->output->data;
        if (!view || !entry->output->enabled)
            continue;
        struct wlr_box bounds = {entry->x, entry->y, entry->width, entry->height};
        struct wlr_box part;
        if (!x12_box_intersection(&part, &area, &bounds))
            continue;
        if (x12_scene_capture(view->scene, pixels, &area, &part)) continue;
        struct wlr_output_state state;
        x12_output_state_init(&state);
        bool ok = x12_capture_clean_frame(entry->output, &state) &&
            read_capture(state.buffer, entry->output, pixels, area, part, bounds);
        x12_output_state_finish(&state);
        if (!ok) {
            free(pixels);
            return NULL;
        }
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
        if (!x12_is_virtual(output))
            snprintf(modes->name, sizeof(modes->name), "%s", output->name);
        struct wlr_output_mode *mode;
        wl_list_for_each(mode, &output->modes, link) {
            unsigned index = x12_mode_add(modes, (struct x12_mode){
                mode->width, mode->height, mode->refresh});
            if (index < X12_MODE_LIMIT && mode->preferred)
                modes->preferred = index;
        }
    } else if (!server->direct && !server->parent && x12_is_virtual(output)) {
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
    if (view->server->parent || !x12_is_virtual(out) || !wl_list_empty(&out->modes)) return true;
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
    x12_presentation_finish(&output->timing);
    x12_sprite_finish(&output->sprite);
    x12_layout_detach(&output->monitor);
    wl_list_remove(&output->copies.clean);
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

/* Keep connector modes by identity. Memory outputs use explicit timings,
 * even when a client selected an advertised mode. */
void x12_mode_state(struct wlr_output_state *state, struct wlr_output_mode *fixed,
                    struct x12_mode timing)
{
    state->committed |= WLR_OUTPUT_STATE_MODE;
    state->allow_reconfiguration = true;
    state->mode_type = fixed ? WLR_OUTPUT_STATE_MODE_FIXED : WLR_OUTPUT_STATE_MODE_CUSTOM;
    state->mode = fixed;
    if (!fixed) {
        state->custom_mode.width = timing.width;
        state->custom_mode.height = timing.height;
        state->custom_mode.refresh = timing.refresh;
    }
}

static bool commit_mode(struct wlr_output *out, struct wlr_output_mode *fixed,
                        struct x12_mode timing)
{
    struct wlr_output_state state;
    x12_output_state_init(&state);
    x12_mode_state(&state, fixed, timing);
    bool ok = wlr_output_commit_state(out, &state);
    x12_output_state_finish(&state);
    if (ok) x12_output_repaint(out);
    return ok;
}

bool x12_commit_timing(struct wlr_output *out, struct x12_mode timing)
{
    return commit_mode(out, NULL, timing);
}

static void new_output(struct wl_listener *listener, void *data)
{
    struct x12_server *server = wl_container_of(listener, server, new_output);
    struct wlr_output *output = data;
    if (!wlr_output_init_render(output, server->allocator, server->renderer))
        goto fail;

    struct wlr_output_state state;
    x12_output_state_init(&state);
    state.committed |= WLR_OUTPUT_STATE_ENABLED;
    state.allow_reconfiguration = true;
    state.enabled = true;
    struct wlr_output_mode *mode = NULL, *candidate;
    wl_list_for_each(candidate, &output->modes, link) {
        if (!mode || candidate->preferred) mode = candidate;
        if (candidate->preferred) break;
    }
    if (mode)
        x12_mode_state(&state, mode, (struct x12_mode){0});
    bool enabled = wlr_output_commit_state(output, &state);
    if (!enabled && server->session && mode) {
        struct wlr_output_mode *fallback;
        wl_list_for_each(fallback, &output->modes, link) {
            if (fallback == mode)
                continue;
            x12_mode_state(&state, fallback, (struct x12_mode){0});
            if (wlr_output_commit_state(output, &state)) {
                enabled = true;
                break;
            }
        }
    }
    x12_output_state_finish(&state);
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
    wl_list_init(&view->copies.clean);
    view->sprite.scene = view->scene;
    view->sprite.server = server;
    if (!view->scene || (!x12_is_virtual(output) && !x12_sprite_renderer(&view->sprite, false))) {
        if (view->scene)
            wlr_scene_output_destroy(view->scene);
        output->data = NULL;
        finish_virtual_modes(view, output);
        free(view);
        goto fail;
    }
    x12_presentation_attach(&view->timing, output);
    if (server->parent) server->parent->timing = &view->timing;
    x12_layout_attach(&server->layout, &view->monitor, view->scene, server->display);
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

/* Build the backend delta without modifying the client's proposed layout.
 * A zero refresh on headless means keep the current frame cadence. */
static bool plan_head(const struct x12_head_state *head, struct wlr_output_state *state)
{
    struct wlr_output *out = head->output;
    struct wlr_output_mode *fixed = head->mode;
    struct x12_mode timing = head->custom;
    if (x12_is_virtual(out)) {
        if (fixed) {
            timing = (struct x12_mode){fixed->width, fixed->height, fixed->refresh};
            fixed = NULL;
        }
        if (!timing.refresh) timing.refresh = out->refresh;
    }
    if (fixed) {
        if (fixed != out->current_mode) x12_mode_state(state, fixed, timing);
    } else {
        if (!timing.width || !timing.height || timing.width > 16384 || timing.height > 16384 ||
            (uint64_t)timing.width * timing.height > 64 * 1024 * 1024 ||
            timing.refresh > 1000000) return false;
        if (out->current_mode || !x12_mode_equal(timing,
                (struct x12_mode){out->width, out->height, out->refresh}))
            x12_mode_state(state, NULL, timing);
    }
    if (!out->enabled) {
        state->committed |= WLR_OUTPUT_STATE_ENABLED;
        state->allow_reconfiguration = true;
        state->enabled = true;
    }
    if (head->scale != out->scale) {
        state->committed |= WLR_OUTPUT_STATE_SCALE;
        state->scale = head->scale;
    }
    if (head->transform != out->transform) {
        state->committed |= WLR_OUTPUT_STATE_TRANSFORM;
        state->transform = head->transform;
    }
    if (head->adaptive != (out->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED)) {
        state->committed |= WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED;
        state->adaptive_sync_enabled = head->adaptive;
    }
    return true;
}

/* Keep coupled connectors together when the driver supports a group
 * transaction. Otherwise test every connector before committing any. */
static bool configure_heads(struct x12_server *server, struct wlr_backend_output_state *states,
                            size_t count, bool apply)
{
    const struct wlr_backend_impl *driver = server->backend->impl;
    if (driver->test) {
        if (!driver->test(server->backend, states, count)) return false;
    } else {
        for (size_t i = 0; i < count; i++) {
            struct wlr_output *out = states[i].output;
            const struct wlr_output_state *state = &states[i].base;
            /* plan_head has already validated the mode and scale. The
             * memory output has no scanout buffer to allocate for a test. */
            if (x12_is_virtual(out)) {
                if (!out->impl->test(out, state)) return false;
            } else if (!wlr_output_test_state(out, state)) return false;
        }
    }
    if (!apply) return true;

    server->layout.configuring = true;
    bool ok = true;
    if (driver->commit) {
        ok = driver->commit(server->backend, states, count);
    } else {
        for (size_t i = 0; i < count && ok; i++)
            if (states[i].base.committed)
                ok = wlr_output_commit_state(states[i].output, &states[i].base);
    }
    server->layout.configuring = false;
    return ok;
}

bool x12_configure_outputs(struct x12_server *server, const struct x12_head_state *heads,
                           size_t count, bool apply)
{
    if ((server->session && !server->session->active) || !count ||
        count != (size_t)wl_list_length(&server->layout.outputs)) return false;

    for (size_t i = 0; i < count; i++) {
        const struct x12_head_state *s = &heads[i];
        struct wlr_output *out = s->output;
        /* Leave room for scaled dimensions and differences between origins. */
        if (s->x < INT32_MIN / 4 || s->x > INT32_MAX / 4 ||
            s->y < INT32_MIN / 4 || s->y > INT32_MAX / 4) return false;
        if (!s->enabled || !x12_layout_get(&server->layout, out) ||
            !(s->scale >= 0.25f && s->scale <= 8.0f)) return false;
        /* Physical framebuffer timings must follow the same scanout and
         * rollback path as RandR. The selected mode belongs to this head. */
        if (server->direct) {
            if (!s->mode || s->transform != out->transform || s->scale != out->scale ||
                count != 1 || s->adaptive || s->x || s->y) return false;
            struct x12_mode mode = {s->mode->width, s->mode->height, s->mode->refresh};
            bool current = s->mode->width == out->width && s->mode->height == out->height &&
                s->mode->refresh == (out->refresh > 0 ? out->refresh : 60000);
            return !apply || current || x12_output_set_mode(server, mode);
        }
    }

    struct wlr_backend_output_state single = {0};
    struct wlr_backend_output_state *states = count == 1 ? &single : calloc(count, sizeof(*states));
    if (!states) return false;
    bool ok = true;
    bool changed = false;
    size_t prepared = 0;
    while (prepared < count && ok) {
        size_t i = prepared++;
        states[i].output = heads[i].output;
        x12_output_state_init(&states[i].base);
        ok = plan_head(&heads[i], &states[i].base);
        changed |= states[i].base.committed != 0;
    }
    /* Position-only updates belong to the layout, not the frame clock. */
    if (ok && changed) ok = configure_heads(server, states, count, apply);
    for (size_t i = 0; i < prepared; i++) x12_output_state_finish(&states[i].base);
    if (states != &single) free(states);
    if (ok && apply) {
        for (size_t i = 0; i < count; i++) {
            const struct x12_head_state *s = &heads[i];
            struct x12_monitor *m = x12_layout_get(&server->layout, s->output);
            m->automatic = false;
            m->x = s->x;
            m->y = s->y;
            x12_output_repaint(s->output);
        }
    }
    return ok;
}

bool x12_output_init(struct x12_server *server)
{
    if (!x12_screencopy_init(server))
        return false;
    server->scene = wlr_scene_create();
    if (!server->scene || !x12_layout_init(&server->layout, server->display) ||
        !x12_presentation_init(server))
        return false;
    if (!x12_management_init(server)) return false;
    server->new_output.notify = new_output;
    wl_signal_add(&server->backend->events.new_output, &server->new_output);
    return true;
}

static struct wlr_output *single_output(struct x12_server *server)
{
    if (wl_list_length(&server->layout.outputs) != 1)
        return NULL;
    struct x12_monitor *entry =
        wl_container_of(server->layout.outputs.next, entry, link);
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
    if (server->parent) return mode.width == (uint32_t)output->width && mode.height == (uint32_t)output->height &&
                               mode.refresh == (uint32_t)output->refresh;
    if (server->direct)
        return x12_fbdev_set_mode(server->direct, mode);

    if (x12_is_virtual(output)) return x12_commit_timing(output, mode);
    struct wlr_output_mode *candidate;
    wl_list_for_each(candidate, &output->modes, link) {
        struct x12_mode native = {candidate->width, candidate->height, candidate->refresh};
        if (x12_mode_equal(mode, native)) return commit_mode(output, candidate, mode);
    }
    return false;
}
