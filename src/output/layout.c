#include "layout.h"
#include "../core/geometry.h"
#include "xdg-output-server.h"
#include <math.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

struct x12_monitor *x12_layout_get(struct x12_layout *layout, struct wlr_output *output)
{
    struct x12_monitor *m;
    wl_list_for_each(m, &layout->outputs, link)
        if (m->output == output) return m;
    return NULL;
}

/* A wl_output binding may outlive its connector. Only return monitors
 * still attached to this layout, even for requests queued before unplug. */
struct x12_monitor *x12_layout_resource(struct x12_layout *layout, struct wl_resource *resource)
{
    return x12_layout_get(layout, wl_resource_get_user_data(resource));
}

void x12_layout_box(struct x12_layout *layout, struct wlr_output *output, struct wlr_box *box)
{
    *box = (struct wlr_box){0};
    struct x12_monitor *m;
    wl_list_for_each(m, &layout->outputs, link) {
        if ((output && output != m->output) || !m->output->enabled) continue;
        if (!box->width) {
            *box = (struct wlr_box){m->x, m->y, m->width, m->height};
            if (output) return;
            continue;
        }
        int right = box->x + box->width, bottom = box->y + box->height;
        if (m->x < box->x) box->x = m->x;
        if (m->y < box->y) box->y = m->y;
        if (m->x + m->width > right) right = m->x + m->width;
        if (m->y + m->height > bottom) bottom = m->y + m->height;
        box->width = right - box->x;
        box->height = bottom - box->y;
    }
}

/* Coordinates are fractional. The far edge belongs to the next monitor. */
struct wlr_output *x12_layout_project(struct x12_layout *layout, double *x, double *y)
{
    if (!isfinite(*x) || !isfinite(*y)) return NULL;
    struct x12_monitor *m;
    struct wlr_output *best = NULL;
    double distance = 0, px = *x, py = *y;
    wl_list_for_each(m, &layout->outputs, link) {
        if (!m->output->enabled || m->width <= 0 || m->height <= 0) continue;
        double cx = *x, cy = *y;
        if (cx < m->x) cx = m->x;
        if (cy < m->y) cy = m->y;
        if (cx >= m->x + m->width) cx = m->x + m->width - 1;
        if (cy >= m->y + m->height) cy = m->y + m->height - 1;
        double dx = *x - cx, dy = *y - cy, d = dx * dx + dy * dy;
        if (!best || d < distance) {
            best = m->output;
            distance = d;
            px = cx;
            py = cy;
        }
        if (!d) break;
    }
    *x = px;
    *y = py;
    return best;
}

struct wlr_output *x12_layout_at(struct x12_layout *layout, double x, double y)
{
    double px = x, py = y;
    struct wlr_output *out = x12_layout_project(layout, &px, &py);
    return px == x && py == y ? out : NULL;
}

struct wlr_output *x12_layout_center(struct x12_layout *layout)
{
    struct wlr_box box;
    x12_layout_box(layout, NULL, &box);
    double x = box.x + box.width * .5, y = box.y + box.height * .5;
    return x12_layout_project(layout, &x, &y);
}

static void output_done(void *data)
{
    struct wlr_output *output = data;
    output->idle_done = NULL;
    struct wl_resource *resource;
    wl_resource_for_each(resource, &output->resources) {
        if (wl_resource_get_version(resource) >= WL_OUTPUT_DONE_SINCE_VERSION)
            wl_output_send_done(resource);
    }
}

/* Version 3 shares the core output batch. Use the same idle slot as
 * mode changes so a single update produces one completion per binding. */
static void schedule_done(struct wlr_output *output)
{
    if (!output->idle_done) {
        output->idle_done = wl_event_loop_add_idle(output->event_loop, output_done, output);
        if (!output->idle_done) output_done(output);
    }
}

static void send_geometry(struct x12_monitor *m, struct wl_resource *resource, bool initial)
{
    int version = wl_resource_get_version(resource);
    zxdg_output_v1_send_logical_position(resource, m->x, m->y);
    zxdg_output_v1_send_logical_size(resource, m->width, m->height);
    if (initial && version >= 2) {
        zxdg_output_v1_send_name(resource, m->output->name);
        if (m->output->description)
            zxdg_output_v1_send_description(resource, m->output->description);
    }
    if (version < 3) zxdg_output_v1_send_done(resource);
    else schedule_done(m->output);
}

static void description_changed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_monitor *m = wl_container_of(listener, m, description);
    struct wl_resource *resource;
    wl_resource_for_each(resource, &m->resources)
        if (wl_resource_get_version(resource) >= 3)
            zxdg_output_v1_send_description(resource, m->output->description ? m->output->description : "");
    schedule_done(m->output);
}

static void release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static void unlink_resource(struct wl_resource *resource)
{
    wl_list_remove(wl_resource_get_link(resource));
}

static void get_output(struct wl_client *client, struct wl_resource *manager, uint32_t id,
                       struct wl_resource *output)
{
    static const struct zxdg_output_v1_interface impl = {.destroy = release};
    struct wl_resource *resource = wl_resource_create(client, &zxdg_output_v1_interface,
                                                     wl_resource_get_version(manager), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    struct x12_monitor *m = x12_layout_resource(wl_resource_get_user_data(manager), output);
    wl_resource_set_implementation(resource, &impl, NULL, unlink_resource);
    wl_list_init(wl_resource_get_link(resource));
    if (!m) return;
    wl_list_insert(&m->resources, wl_resource_get_link(resource));
    send_geometry(m, resource, true);
}

static void bind_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct zxdg_output_manager_v1_interface impl = {
        .destroy = release, .get_xdg_output = get_output,
    };
    struct wl_resource *resource = wl_resource_create(client, &zxdg_output_manager_v1_interface,
                                                     version, id);
    if (resource) wl_resource_set_implementation(resource, &impl, data, NULL);
    else wl_client_post_no_memory(client);
}

bool x12_layout_init(struct x12_layout *layout, struct wl_display *display)
{
    wl_list_init(&layout->outputs);
    wl_signal_init(&layout->change);
    return wl_global_create(display, &zxdg_output_manager_v1_interface, 3, layout, bind_manager) != NULL;
}

static void logical_size(const struct wlr_output *out, int *width, int *height)
{
    bool swap = x12_buffer_axes(out->transform).swap;
    *width = (swap ? out->height : out->width) / out->scale;
    *height = (swap ? out->width : out->height) / out->scale;
}

/* Place automatic outputs after manually positioned ones. Publish only once
 * all heads in a display configuration have their final logical positions. */
void x12_layout_update(struct x12_layout *layout)
{
    struct x12_monitor *m;
    int right = 0;
    wl_list_for_each(m, &layout->outputs, link) {
        if (!m->automatic && m->output->enabled) {
            int w, h;
            logical_size(m->output, &w, &h);
            if (m->x + w > right) right = m->x + w;
        }
    }
    wl_list_for_each(m, &layout->outputs, link) {
        int w, h;
        logical_size(m->output, &w, &h);
        if (m->automatic) {
            m->x = right;
            m->y = 0;
            if (m->output->enabled) right += w;
        }
        if (w == m->width && h == m->height && m->x == m->scene->x && m->y == m->scene->y)
            continue;
        m->width = w;
        m->height = h;
        wlr_scene_output_set_position(m->scene, m->x, m->y);
        struct wl_resource *resource;
        wl_resource_for_each(resource, &m->resources) send_geometry(m, resource, false);
    }
    wl_signal_emit_mutable(&layout->change, layout);
}

static void committed(struct wl_listener *listener, void *data)
{
    struct x12_monitor *m = wl_container_of(listener, m, commit);
    struct wlr_output_event_commit *event = data;
    if (!m->layout->configuring && (event->state->committed &
        (WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_ENABLED |
         WLR_OUTPUT_STATE_SCALE | WLR_OUTPUT_STATE_TRANSFORM |
         WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED)))
        x12_layout_update(m->layout);
}

void x12_layout_attach(struct x12_layout *layout, struct x12_monitor *m,
                       struct wlr_scene_output *scene, struct wl_display *display)
{
    m->layout = layout;
    m->scene = scene;
    m->output = scene->output;
    m->automatic = true;
    wl_list_init(&m->resources);
    wl_list_insert(layout->outputs.prev, &m->link);
    m->commit.notify = committed;
    m->description.notify = description_changed;
    wl_signal_add(&m->output->events.commit, &m->commit);
    wl_signal_add(&m->output->events.description, &m->description);
    wlr_output_create_global(m->output, display);
    x12_layout_update(layout);
}

void x12_layout_detach(struct x12_monitor *m)
{
    wl_list_remove(&m->commit.link);
    wl_list_remove(&m->description.link);
    wl_list_remove(&m->link);
    /* Existing xdg_output objects become inert until the client destroys them. */
    while (!wl_list_empty(&m->resources)) {
        struct wl_list *link = m->resources.next;
        wl_list_remove(link);
        wl_list_init(link);
    }
    x12_layout_update(m->layout);
}
