#include "management.h"
#include "output-management-server.h"
#include "../server/server.h"
#include <stdlib.h>
#include <wlr/types/wlr_output.h>

/* Bindings have independent lifetimes. A configuration can outlive the
 * manager that created it, so it only keeps a snapshot and a layout serial. */
struct manager {
    struct wl_list link, heads;
    struct wl_resource *resource;
    struct x12_server *server;
};

struct head {
    struct wl_list link, modes;
    struct wl_resource *resource;
    struct x12_head_state state;
};

struct mode {
    struct wl_list link;
    struct wl_resource *resource;
    struct wlr_output *output;
    struct wlr_output_mode *fixed;
};

struct configuration {
    struct x12_server *server;
    struct wl_resource *resource;
    struct wl_list changes;
    uint32_t serial;
    bool used, cancelled;
};

struct change {
    struct wl_list link;
    struct configuration *config;
    struct wl_resource *resource;
    struct x12_head_state state;
    unsigned fields;
};

static void release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static struct wl_resource *child(struct wl_resource *parent, const struct wl_interface *iface,
                                 uint32_t id)
{
    struct wl_resource *res = wl_resource_create(wl_resource_get_client(parent), iface,
                                                 wl_resource_get_version(parent), id);
    if (!res) wl_resource_post_no_memory(parent);
    return res;
}

static void mode_destroy(struct wl_resource *res)
{
    struct mode *mode = wl_resource_get_user_data(res);
    if (!mode) return;
    wl_list_remove(&mode->link);
    wl_resource_set_user_data(res, NULL);
    free(mode);
}

static void retire_mode(struct mode *mode, bool notify)
{
    struct wl_resource *res = mode->resource;
    if (notify) zwlr_output_mode_v1_send_finished(res);
    mode_destroy(res);
    if (wl_resource_get_version(res) < ZWLR_OUTPUT_MODE_V1_RELEASE_SINCE_VERSION)
        wl_resource_destroy(res);
}

static void head_destroy(struct wl_resource *res)
{
    struct head *head = wl_resource_get_user_data(res);
    if (head) head->resource = NULL;
}

static void retire_head(struct head *head, bool notify)
{
    struct mode *mode, *tmp;
    wl_list_for_each_safe(mode, tmp, &head->modes, link) retire_mode(mode, notify);
    struct wl_resource *res = head->resource;
    if (res) {
        if (notify) zwlr_output_head_v1_send_finished(res);
        wl_resource_set_user_data(res, NULL);
        if (wl_resource_get_version(res) < ZWLR_OUTPUT_HEAD_V1_RELEASE_SINCE_VERSION)
            wl_resource_destroy(res);
    }
    wl_list_remove(&head->link);
    free(head);
}

static void manager_destroy(struct wl_resource *res)
{
    struct manager *manager = wl_resource_get_user_data(res);
    struct head *head, *tmp;
    wl_list_for_each_safe(head, tmp, &manager->heads, link) retire_head(head, false);
    wl_list_remove(&manager->link);
    free(manager);
}

static struct x12_head_state snapshot(struct x12_monitor *monitor)
{
    struct wlr_output *out = monitor->output;
    struct x12_head_state state = {
        .output = out, .enabled = out->enabled, .mode = out->current_mode,
        .x = monitor->x, .y = monitor->y, .transform = out->transform, .scale = out->scale,
        .adaptive = out->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED,
    };
    /* Virtual outputs commit custom timings but advertise fixed RandR modes. */
    if (!state.mode) {
        struct wlr_output_mode *mode;
        wl_list_for_each(mode, &out->modes, link) {
            if (mode->width == out->width && mode->height == out->height &&
                mode->refresh == (out->refresh > 0 ? out->refresh : 60000)) {
                state.mode = mode;
                break;
            }
        }
        if (!state.mode) state.custom = (struct x12_mode){out->width, out->height, out->refresh};
    }
    return state;
}

static struct wl_resource *add_mode(struct head *head, struct wlr_output_mode *fixed)
{
    static const struct zwlr_output_mode_v1_interface impl = {.release = release};
    struct mode *mode = calloc(1, sizeof(*mode));
    if (!mode) {
        wl_resource_post_no_memory(head->resource);
        return NULL;
    }
    struct wl_resource *res = child(head->resource, &zwlr_output_mode_v1_interface, 0);
    if (!res) {
        free(mode);
        return NULL;
    }
    mode->resource = res;
    mode->output = head->state.output;
    mode->fixed = fixed;
    wl_list_insert(head->modes.prev, &mode->link);
    wl_resource_set_implementation(res, &impl, mode, mode_destroy);
    zwlr_output_head_v1_send_mode(head->resource, res);
    struct x12_mode timing = head->state.custom;
    if (fixed) timing = (struct x12_mode){fixed->width, fixed->height, fixed->refresh};
    zwlr_output_mode_v1_send_size(res, timing.width, timing.height);
    if (timing.refresh) zwlr_output_mode_v1_send_refresh(res, timing.refresh);
    if (fixed && fixed->preferred) zwlr_output_mode_v1_send_preferred(res);
    return res;
}

static void send_current_mode(struct head *head)
{
    struct mode *mode, *previous = NULL;
    struct wl_resource *current = NULL;
    wl_list_for_each(mode, &head->modes, link) {
        if (!mode->fixed) previous = mode;
        else if (mode->fixed == head->state.mode) current = mode->resource;
    }
    /* Allocate before retiring the old custom mode. On v1/v2 its server
     * ID could otherwise be reused in the same batch of events. */
    if (!current) current = add_mode(head, head->state.mode);
    if (current) zwlr_output_head_v1_send_current_mode(head->resource, current);
    if (previous) retire_mode(previous, true);
}

static bool update_head(struct head *head, struct x12_monitor *monitor, bool initial)
{
    struct x12_head_state old = head->state, now = snapshot(monitor);
    head->state = now;
    struct wl_resource *res = head->resource;
    bool changed = initial || old.enabled != now.enabled;
    if (changed && res) zwlr_output_head_v1_send_enabled(res, now.enabled);
    if (!now.enabled) return changed;
    bool all = initial || !old.enabled;
    if (all || old.mode != now.mode || !x12_mode_equal(old.custom, now.custom)) {
        if (res) send_current_mode(head);
        changed = true;
    }
    if (all || old.x != now.x || old.y != now.y) {
        if (res) zwlr_output_head_v1_send_position(res, now.x, now.y);
        changed = true;
    }
    if (all || old.transform != now.transform) {
        if (res) zwlr_output_head_v1_send_transform(res, now.transform);
        changed = true;
    }
    if (all || old.scale != now.scale) {
        if (res) zwlr_output_head_v1_send_scale(res, wl_fixed_from_double(now.scale));
        changed = true;
    }
    if (all || old.adaptive != now.adaptive) {
        if (res && wl_resource_get_version(res) >= ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_SINCE_VERSION)
            zwlr_output_head_v1_send_adaptive_sync(res, now.adaptive);
        changed = true;
    }
    return changed;
}

static void add_head(struct manager *manager, struct x12_monitor *monitor)
{
    static const struct zwlr_output_head_v1_interface impl = {.release = release};
    struct head *head = calloc(1, sizeof(*head));
    if (!head) {
        wl_resource_post_no_memory(manager->resource);
        return;
    }
    struct wl_resource *res = child(manager->resource, &zwlr_output_head_v1_interface, 0);
    if (!res) {
        free(head);
        return;
    }
    head->resource = res;
    wl_list_init(&head->modes);
    wl_list_insert(manager->heads.prev, &head->link);
    wl_resource_set_implementation(res, &impl, head, head_destroy);
    struct wlr_output *out = monitor->output;
    zwlr_output_manager_v1_send_head(manager->resource, res);
    zwlr_output_head_v1_send_name(res, out->name);
    zwlr_output_head_v1_send_description(res, out->description ? out->description : out->name);
    if (out->phys_width > 0 && out->phys_height > 0)
        zwlr_output_head_v1_send_physical_size(res, out->phys_width, out->phys_height);
    if (wl_resource_get_version(res) >= ZWLR_OUTPUT_HEAD_V1_MAKE_SINCE_VERSION) {
        if (out->make) zwlr_output_head_v1_send_make(res, out->make);
        if (out->model) zwlr_output_head_v1_send_model(res, out->model);
        if (out->serial) zwlr_output_head_v1_send_serial_number(res, out->serial);
    }
    head->state.output = out;
    struct wlr_output_mode *mode;
    wl_list_for_each(mode, &out->modes, link) add_mode(head, mode);
    update_head(head, monitor, true);
}

static void publish(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_server *server = wl_container_of(listener, server, layout_changed);
    struct manager *manager;
    bool changed = wl_list_empty(&server->output_managers);
    wl_list_for_each(manager, &server->output_managers, link) {
        struct head *head, *tmp;
        wl_list_for_each_safe(head, tmp, &manager->heads, link) {
            if (!x12_layout_get(&server->layout, head->state.output)) {
                retire_head(head, true);
                changed = true;
            }
        }
        struct x12_monitor *monitor;
        wl_list_for_each(monitor, &server->layout.outputs, link) {
            struct head *found = NULL;
            wl_list_for_each(head, &manager->heads, link)
                if (head->state.output == monitor->output) { found = head; break; }
            if (found) changed |= update_head(found, monitor, false);
            else {
                add_head(manager, monitor);
                changed = true;
            }
        }
    }
    if (!changed) return;
    server->output_serial = wl_display_next_serial(server->display);
    wl_list_for_each(manager, &server->output_managers, link)
        zwlr_output_manager_v1_send_done(manager->resource, server->output_serial);
}

static bool unused(struct configuration *config)
{
    if (!config->used) return true;
    wl_resource_post_error(config->resource, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED,
                           "configuration already submitted");
    return false;
}

static struct change *set_field(struct wl_resource *res, unsigned field)
{
    struct change *change = wl_resource_get_user_data(res);
    if (!unused(change->config)) return NULL;
    if (change->fields & field) {
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_ALREADY_SET,
                               "property already set");
        return NULL;
    }
    change->fields |= field;
    return change;
}

enum property { MODE = 1, POSITION = 2, TRANSFORM = 4, SCALE = 8, ADAPTIVE = 16 };

static void set_mode(struct wl_client *client, struct wl_resource *res, struct wl_resource *target)
{
    (void)client;
    struct change *change = set_field(res, MODE);
    if (!change) return;
    struct mode *mode = wl_resource_get_user_data(target);
    if (!mode || !change->state.output) {
        change->config->cancelled = true;
        return;
    }
    if (mode->output != change->state.output) {
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_MODE,
                               "mode belongs to another output");
        return;
    }
    change->state.mode = mode->fixed;
}

static void custom_mode(struct wl_client *client, struct wl_resource *res,
                        int32_t width, int32_t height, int32_t refresh)
{
    (void)client;
    struct change *change = set_field(res, MODE);
    if (!change) return;
    if (width <= 0 || height <= 0 || refresh < 0) {
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_CUSTOM_MODE,
                               "invalid custom timing");
        return;
    }
    change->state.mode = NULL;
    change->state.custom = (struct x12_mode){width, height, refresh};
}

static void position(struct wl_client *client, struct wl_resource *res, int32_t x, int32_t y)
{
    (void)client;
    struct change *change = set_field(res, POSITION);
    if (!change) return;
    change->state.x = x;
    change->state.y = y;
}

static void transform(struct wl_client *client, struct wl_resource *res, int32_t value)
{
    (void)client;
    struct change *change = set_field(res, TRANSFORM);
    if (!change) return;
    if (value < 0 || value > WL_OUTPUT_TRANSFORM_FLIPPED_270)
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_TRANSFORM,
                               "invalid transform");
    else change->state.transform = value;
}

static void scale(struct wl_client *client, struct wl_resource *res, wl_fixed_t value)
{
    (void)client;
    struct change *change = set_field(res, SCALE);
    if (!change) return;
    if (value <= 0)
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_SCALE,
                               "scale must be positive");
    else change->state.scale = wl_fixed_to_double(value);
}

static void adaptive(struct wl_client *client, struct wl_resource *res, uint32_t value)
{
    (void)client;
    struct change *change = set_field(res, ADAPTIVE);
    if (!change) return;
    if (value > ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_ENABLED)
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_ADAPTIVE_SYNC_STATE,
                               "invalid adaptive sync state");
    else change->state.adaptive = value;
}

static void change_destroy(struct wl_resource *res)
{
    struct change *change = wl_resource_get_user_data(res);
    change->resource = NULL;
}

static void configuration_destroy(struct wl_resource *res)
{
    struct configuration *config = wl_resource_get_user_data(res);
    struct change *change, *tmp;
    wl_list_for_each_safe(change, tmp, &config->changes, link) {
        if (change->resource) wl_resource_destroy(change->resource);
        wl_list_remove(&change->link);
        free(change);
    }
    free(config);
}

static void configure_head(struct wl_resource *res, uint32_t id, struct wl_resource *target)
{
    static const struct zwlr_output_configuration_head_v1_interface impl = {
        .set_mode = set_mode, .set_custom_mode = custom_mode, .set_position = position,
        .set_transform = transform, .set_scale = scale, .set_adaptive_sync = adaptive,
    };
    struct configuration *config = wl_resource_get_user_data(res);
    if (!unused(config)) return;
    struct head *head = wl_resource_get_user_data(target);
    struct change *change;
    if (!head) config->cancelled = true;
    wl_list_for_each(change, &config->changes, link) {
        if (head && change->state.output == head->state.output) {
            wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_CONFIGURED_HEAD,
                                   "output configured twice");
            return;
        }
    }
    change = calloc(1, sizeof(*change));
    if (!change) {
        wl_resource_post_no_memory(res);
        return;
    }
    change->config = config;
    if (head) change->state = head->state;
    change->state.enabled = id != 0;
    wl_list_insert(config->changes.prev, &change->link);
    if (id) {
        change->resource = child(res, &zwlr_output_configuration_head_v1_interface, id);
        if (change->resource)
            wl_resource_set_implementation(change->resource, &impl, change, change_destroy);
    }
}

static void enable(struct wl_client *client, struct wl_resource *res,
                   uint32_t id, struct wl_resource *target)
{
    (void)client;
    configure_head(res, id, target);
}

static void disable(struct wl_client *client, struct wl_resource *res, struct wl_resource *target)
{
    (void)client;
    configure_head(res, 0, target);
}

static void submit(struct wl_resource *res, bool apply)
{
    struct configuration *config = wl_resource_get_user_data(res);
    if (!unused(config)) return;
    config->used = true;
    struct x12_server *server = config->server;
    /* Check before using any output or mode pointers saved in the snapshot. */
    if (config->cancelled || config->serial != server->output_serial) {
        zwlr_output_configuration_v1_send_cancelled(res);
        return;
    }
    int count = wl_list_length(&config->changes);
    if (count != wl_list_length(&server->layout.outputs)) {
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_UNCONFIGURED_HEAD,
                               "missing output");
        return;
    }
    struct x12_head_state single;
    struct x12_head_state *states = count == 1 ? &single : calloc(count, sizeof(*states));
    if (!states && count) {
        wl_resource_post_no_memory(res);
        return;
    }
    struct change *change;
    size_t i = 0;
    wl_list_for_each(change, &config->changes, link) states[i++] = change->state;
    bool ok = x12_configure_outputs(server, states, count, apply);
    if (states != &single) free(states);
    if (ok) zwlr_output_configuration_v1_send_succeeded(res);
    else zwlr_output_configuration_v1_send_failed(res);
    if (apply && ok) x12_layout_update(&server->layout);
}

static void test(struct wl_client *client, struct wl_resource *res)
{
    (void)client;
    submit(res, false);
}

static void apply(struct wl_client *client, struct wl_resource *res)
{
    (void)client;
    submit(res, true);
}

static void create_configuration(struct wl_client *client, struct wl_resource *res,
                                 uint32_t id, uint32_t serial)
{
    (void)client;
    static const struct zwlr_output_configuration_v1_interface impl = {
        .enable_head = enable, .disable_head = disable, .apply = apply, .test = test,
        .destroy = release,
    };
    struct manager *manager = wl_resource_get_user_data(res);
    struct configuration *config = calloc(1, sizeof(*config));
    if (!config) {
        wl_resource_post_no_memory(res);
        return;
    }
    config->resource = child(res, &zwlr_output_configuration_v1_interface, id);
    if (!config->resource) {
        free(config);
        return;
    }
    config->server = manager->server;
    config->serial = serial;
    config->cancelled = serial != manager->server->output_serial;
    wl_list_init(&config->changes);
    wl_resource_set_implementation(config->resource, &impl, config, configuration_destroy);
}

static void stop(struct wl_client *client, struct wl_resource *res)
{
    (void)client;
    zwlr_output_manager_v1_send_finished(res);
    wl_resource_destroy(res);
}

static void bind_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct zwlr_output_manager_v1_interface impl = {
        .create_configuration = create_configuration, .stop = stop,
    };
    struct x12_server *server = data;
    struct manager *manager = calloc(1, sizeof(*manager));
    if (manager) manager->resource = wl_resource_create(client, &zwlr_output_manager_v1_interface,
                                                        version, id);
    if (!manager || !manager->resource) {
        free(manager);
        wl_client_post_no_memory(client);
        return;
    }
    manager->server = server;
    wl_list_init(&manager->heads);
    wl_list_insert(&server->output_managers, &manager->link);
    wl_resource_set_implementation(manager->resource, &impl, manager, manager_destroy);
    struct x12_monitor *monitor;
    wl_list_for_each(monitor, &server->layout.outputs, link) add_head(manager, monitor);
    zwlr_output_manager_v1_send_done(manager->resource, server->output_serial);
}

bool x12_management_init(struct x12_server *server)
{
    wl_list_init(&server->output_managers);
    server->layout_changed.notify = publish;
    wl_signal_add(&server->layout.change, &server->layout_changed);
    return wl_global_create(server->display, &zwlr_output_manager_v1_interface, 4,
                            server, bind_manager) != NULL;
}
