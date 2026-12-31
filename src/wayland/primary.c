#define _POSIX_C_SOURCE 200809L
#include "primary.h"
#include "../server/server.h"
#include "primary-server.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/types/wlr_seat.h>

struct device {
    struct wl_list link;
    struct x12_server *server;
    struct wl_resource *resource, *offer;
    bool focused;
};

struct source {
    struct x12_primary_source base;
    struct x12_primary *primary;
    struct wl_resource *resource;
};

static void release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static bool offered(struct x12_primary_source *source, const char *mime)
{
    char **type;
    wl_array_for_each(type, &source->mime_types)
        if (!strcmp(*type, mime)) return true;
    return false;
}

static void receive(struct wl_client *client, struct wl_resource *resource,
                    const char *mime, int32_t fd)
{
    (void)client;
    struct device *device = wl_resource_get_user_data(resource);
    if (device && device->focused) {
        struct x12_primary_source *source = device->server->primary.source;
        if (source && offered(source, mime)) {
            source->send(source, mime, fd);
            return;
        }
    }
    close(fd);
}

static void drop_offer(struct wl_resource *resource)
{
    struct device *device = wl_resource_get_user_data(resource);
    if (device) device->offer = NULL;
}

/* Clients own the offer resource. A stale offer must never resolve to the
 * next owner's data, even after focus returns to the same client. */
static void revoke(struct device *device)
{
    if (device->offer) wl_resource_set_user_data(device->offer, NULL);
    device->offer = NULL;
}

static void announce(struct device *device)
{
    static const struct zwp_primary_selection_offer_v1_interface impl = {
        .receive = receive, .destroy = release,
    };
    revoke(device);
    struct x12_primary_source *source = device->server->primary.source;
    if (device->focused && source) {
        struct wl_client *client = wl_resource_get_client(device->resource);
        device->offer = wl_resource_create(client, &zwp_primary_selection_offer_v1_interface, 1, 0);
        if (!device->offer) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(device->offer, &impl, device, drop_offer);
        zwp_primary_selection_device_v1_send_data_offer(device->resource, device->offer);
        char **type;
        wl_array_for_each(type, &source->mime_types)
            zwp_primary_selection_offer_v1_send_offer(device->offer, *type);
    }
    zwp_primary_selection_device_v1_send_selection(device->resource, device->offer);
}

static void update_focus(struct device *device)
{
    struct wlr_seat_client *focus = device->server->seat->keyboard_state.focused_client;
    bool focused = focus && focus->client == wl_resource_get_client(device->resource);
    if (device->focused == focused) return;
    device->focused = focused;
    announce(device);
}

static void focus_changed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_primary *primary = wl_container_of(listener, primary, focus);
    struct device *device;
    wl_list_for_each(device, &primary->devices, link) update_focus(device);
}

static void dispose(struct x12_primary_source *source)
{
    char **type;
    wl_array_for_each(type, &source->mime_types) free(*type);
    wl_array_release(&source->mime_types);
    source->destroy(source);
}

void x12_primary_set(struct x12_primary *primary, struct x12_primary_source *source,
                     uint32_t serial)
{
    primary->serial = serial;
    if (primary->source == source) return;
    if (primary->source) dispose(primary->source);
    primary->source = source;
    struct device *device;
    wl_list_for_each(device, &primary->devices, link)
        if (device->focused) announce(device);
    wl_signal_emit_mutable(&primary->changed, primary);
}

static void set_selection(struct wl_client *client, struct wl_resource *resource,
                          struct wl_resource *owner, uint32_t serial)
{
    struct device *device = wl_resource_get_user_data(resource);
    struct x12_primary *primary = &device->server->primary;
    struct wlr_seat_client *focus = device->server->seat->keyboard_state.focused_client;
    struct source *source = owner ? wl_resource_get_user_data(owner) : NULL;
    if ((owner && !source) || !focus || focus->client != client ||
        !wlr_seat_client_validate_event_serial(focus, serial) ||
        (primary->source && (int32_t)(serial - primary->serial) < 0)) return;
    x12_primary_set(primary, source ? &source->base : NULL, serial);
}

static void drop_device(struct wl_resource *resource)
{
    struct device *device = wl_resource_get_user_data(resource);
    revoke(device);
    wl_list_remove(&device->link);
    free(device);
}

static void get_device(struct wl_client *client, struct wl_resource *manager,
                       uint32_t id, struct wl_resource *seat)
{
    static const struct zwp_primary_selection_device_v1_interface impl = {
        .set_selection = set_selection, .destroy = release,
    };
    /* X12 exposes one seat. The device outlives the client's wl_seat binding. */
    (void)seat;
    struct device *device = calloc(1, sizeof(*device));
    if (device)
        device->resource = wl_resource_create(client, &zwp_primary_selection_device_v1_interface, 1, id);
    if (!device || !device->resource) {
        free(device);
        wl_client_post_no_memory(client);
        return;
    }
    device->server = wl_resource_get_user_data(manager);
    wl_resource_set_implementation(device->resource, &impl, device, drop_device);
    wl_list_insert(&device->server->primary.devices, &device->link);
    update_focus(device);
}

static void send_data(struct x12_primary_source *base, const char *mime, int fd)
{
    struct source *source = wl_container_of(base, source, base);
    zwp_primary_selection_source_v1_send_send(source->resource, mime, fd);
    close(fd);
}

static void cancel(struct x12_primary_source *base)
{
    struct source *source = wl_container_of(base, source, base);
    if (source->resource) {
        wl_resource_set_user_data(source->resource, NULL);
        zwp_primary_selection_source_v1_send_cancelled(source->resource);
    }
    free(source);
}

static void drop_source(struct wl_resource *resource)
{
    struct source *source = wl_resource_get_user_data(resource);
    if (!source) return;
    source->resource = NULL;
    if (source->primary->source == &source->base)
        x12_primary_set(source->primary, NULL, source->primary->serial);
    else
        dispose(&source->base);
}

static void offer(struct wl_client *client, struct wl_resource *resource, const char *mime)
{
    struct source *source = wl_resource_get_user_data(resource);
    if (!source || source->primary->source == &source->base || offered(&source->base, mime)) return;
    char *copy = strdup(mime);
    char **slot = copy ? wl_array_add(&source->base.mime_types, sizeof(*slot)) : NULL;
    if (!slot) {
        free(copy);
        wl_client_post_no_memory(client);
        return;
    }
    *slot = copy;
}

static void create_source(struct wl_client *client, struct wl_resource *manager, uint32_t id)
{
    static const struct zwp_primary_selection_source_v1_interface impl = {
        .offer = offer, .destroy = release,
    };
    struct source *source = calloc(1, sizeof(*source));
    if (source)
        source->resource = wl_resource_create(client, &zwp_primary_selection_source_v1_interface, 1, id);
    if (!source || !source->resource) {
        free(source);
        wl_client_post_no_memory(client);
        return;
    }
    struct x12_server *server = wl_resource_get_user_data(manager);
    source->primary = &server->primary;
    source->base.send = send_data;
    source->base.destroy = cancel;
    wl_array_init(&source->base.mime_types);
    wl_resource_set_implementation(source->resource, &impl, source, drop_source);
}

static void bind_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct zwp_primary_selection_device_manager_v1_interface impl = {
        .create_source = create_source, .get_device = get_device, .destroy = release,
    };
    struct wl_resource *resource = wl_resource_create(client,
        &zwp_primary_selection_device_manager_v1_interface, version, id);
    if (resource) wl_resource_set_implementation(resource, &impl, data, NULL);
    else wl_client_post_no_memory(client);
}

bool x12_primary_init(struct x12_server *server)
{
    struct x12_primary *primary = &server->primary;
    wl_list_init(&primary->devices);
    wl_signal_init(&primary->changed);
    primary->focus.notify = focus_changed;
    wl_signal_add(&server->seat->keyboard_state.events.focus_change, &primary->focus);
    return wl_global_create(server->display, &zwp_primary_selection_device_manager_v1_interface,
                            1, server, bind_manager) != NULL;
}
