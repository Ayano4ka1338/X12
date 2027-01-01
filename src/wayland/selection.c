#define _POSIX_C_SOURCE 200809L
#include "surface.h"
#include "selection.h"
#include "../input/seat.h"
#include "../server/server.h"
#include "../x11/server.h"
#include "primary-server.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_compositor.h>

struct device {
    struct wl_list link;
    struct x12_selection *selection;
    struct wl_resource *resource, *offer;
    struct x12_drag *target_drag;
    bool focused;
};

struct source {
    struct x12_selection_source base;
    struct x12_selection *selection;
    struct wl_resource *resource;
    struct x12_drag *drag;
    uint32_t actions;
    bool actions_set;
};

static void release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static bool offered(struct x12_selection_source *source, const char *mime)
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
        struct x12_selection_source *source = device->selection->source;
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

static void clipboard_accept(struct wl_client *client, struct wl_resource *offer,
                             uint32_t serial, const char *mime)
{
    (void)client;
    (void)offer;
    (void)serial;
    (void)mime;
}

static void clipboard_finish(struct wl_client *client, struct wl_resource *offer)
{
    (void)client;
    wl_resource_post_error(offer, WL_DATA_OFFER_ERROR_INVALID_OFFER, "not a drag offer");
}

static void clipboard_actions(struct wl_client *client, struct wl_resource *offer,
                              uint32_t actions, uint32_t preferred)
{
    (void)actions;
    (void)preferred;
    clipboard_finish(client, offer);
}

static void announce(struct device *device)
{
    static const struct zwp_primary_selection_offer_v1_interface primary_impl = {
        .receive = receive, .destroy = release,
    };
    static const struct wl_data_offer_interface regular_impl = {
        .accept = clipboard_accept, .receive = receive, .destroy = release,
        .finish = clipboard_finish, .set_actions = clipboard_actions,
    };
    revoke(device);
    bool primary = device->selection->primary;
    struct x12_selection_source *source = device->selection->source;
    if (device->focused && source) {
        struct wl_client *client = wl_resource_get_client(device->resource);
        device->offer = wl_resource_create(client, primary ?
            &zwp_primary_selection_offer_v1_interface : &wl_data_offer_interface,
            wl_resource_get_version(device->resource), 0);
        if (!device->offer) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(device->offer,
            primary ? (const void *)&primary_impl : &regular_impl, device, drop_offer);
        if (primary) zwp_primary_selection_device_v1_send_data_offer(device->resource, device->offer);
        else wl_data_device_send_data_offer(device->resource, device->offer);
        char **type;
        wl_array_for_each(type, &source->mime_types) {
            if (primary) zwp_primary_selection_offer_v1_send_offer(device->offer, *type);
            else wl_data_offer_send_offer(device->offer, *type);
        }
    }
    if (primary) zwp_primary_selection_device_v1_send_selection(device->resource, device->offer);
    else wl_data_device_send_selection(device->resource, device->offer);
}

static void update_focus(struct device *device)
{
    struct wlr_seat_client *focus = device->selection->server->seat->keyboard_state.focused_client;
    bool focused = focus && focus->client == wl_resource_get_client(device->resource);
    if (device->focused == focused) return;
    device->focused = focused;
    announce(device);
}

static void focus_changed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_selection *selection = wl_container_of(listener, selection, focus);
    struct device *device;
    wl_list_for_each(device, &selection->devices, link) update_focus(device);
}

static void dispose(struct x12_selection_source *source)
{
    char **type;
    wl_array_for_each(type, &source->mime_types) free(*type);
    wl_array_release(&source->mime_types);
    source->destroy(source);
}

void x12_selection_set(struct x12_selection *selection, struct x12_selection_source *source,
                     uint32_t serial)
{
    selection->serial = serial;
    if (selection->source == source) return;
    if (selection->source) dispose(selection->source);
    selection->source = source;
    struct device *device;
    wl_list_for_each(device, &selection->devices, link)
        if (device->focused) announce(device);
    wl_signal_emit_mutable(&selection->changed, selection);
}

static void set_selection(struct wl_client *client, struct wl_resource *resource,
                          struct wl_resource *owner, uint32_t serial)
{
    struct device *device = wl_resource_get_user_data(resource);
    struct x12_selection *selection = device->selection;
    struct wlr_seat_client *focus = device->selection->server->seat->keyboard_state.focused_client;
    struct source *source = owner ? wl_resource_get_user_data(owner) : NULL;
    if (source && (source->drag || source->actions_set)) {
        wl_resource_post_error(owner, WL_DATA_SOURCE_ERROR_INVALID_SOURCE, "drag source used for selection");
        return;
    }
    if ((owner && !source) || !focus || focus->client != client ||
        !x12_seat_valid_serial(focus, serial) ||
        (selection->source && (int32_t)(serial - selection->serial) < 0)) return;
    x12_selection_set(selection, source ? &source->base : NULL, serial);
}

#include "drag.inc"

static void drop_device(struct wl_resource *resource)
{
    struct device *device = wl_resource_get_user_data(resource);
    if (device->target_drag) drag_leave(device->target_drag, false);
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
    static const struct wl_data_device_interface regular = {
        .start_drag = start_drag, .set_selection = set_selection, .release = release,
    };
    struct x12_selection *selection = wl_resource_get_user_data(manager);
    /* X12 exposes one seat. The device outlives the client's wl_seat binding. */
    (void)seat;
    struct device *device = calloc(1, sizeof(*device));
    if (device)
        device->resource = wl_resource_create(client, selection->primary ?
            &zwp_primary_selection_device_v1_interface : &wl_data_device_interface,
            wl_resource_get_version(manager), id);
    if (!device || !device->resource) {
        free(device);
        wl_client_post_no_memory(client);
        return;
    }
    device->selection = selection;
    wl_resource_set_implementation(device->resource,
        selection->primary ? (const void *)&impl : &regular, device, drop_device);
    wl_list_insert(&selection->devices, &device->link);
    update_focus(device);
}

static void send_data(struct x12_selection_source *base, const char *mime, int fd)
{
    struct source *source = wl_container_of(base, source, base);
    if (source->selection->primary) zwp_primary_selection_source_v1_send_send(source->resource, mime, fd);
    else wl_data_source_send_send(source->resource, mime, fd);
    close(fd);
}

static void cancel(struct x12_selection_source *base)
{
    struct source *source = wl_container_of(base, source, base);
    if (source->resource) {
        wl_resource_set_user_data(source->resource, NULL);
        if (source->selection->primary) zwp_primary_selection_source_v1_send_cancelled(source->resource);
        else wl_data_source_send_cancelled(source->resource);
    }
    free(source);
}

static void drop_source(struct wl_resource *resource)
{
    struct source *source = wl_resource_get_user_data(resource);
    if (!source) return;
    source->resource = NULL;
    if (source->drag) drag_cancel(source->drag);
    else if (source->selection->source == &source->base)
        x12_selection_set(source->selection, NULL, source->selection->serial);
    else
        dispose(&source->base);
}

static void offer(struct wl_client *client, struct wl_resource *resource, const char *mime)
{
    struct source *source = wl_resource_get_user_data(resource);
    if (!source || source->drag || source->selection->source == &source->base || offered(&source->base, mime)) return;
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
    static const struct wl_data_source_interface regular = {
        .offer = offer, .destroy = release, .set_actions = source_actions,
    };
    struct x12_selection *selection = wl_resource_get_user_data(manager);
    struct source *source = calloc(1, sizeof(*source));
    if (source)
        source->resource = wl_resource_create(client, selection->primary ?
            &zwp_primary_selection_source_v1_interface : &wl_data_source_interface,
            wl_resource_get_version(manager), id);
    if (!source || !source->resource) {
        free(source);
        wl_client_post_no_memory(client);
        return;
    }
    source->selection = selection;
    source->base.send = send_data;
    source->base.destroy = cancel;
    wl_array_init(&source->base.mime_types);
    wl_resource_set_implementation(source->resource,
        selection->primary ? (const void *)&impl : &regular, source, drop_source);
}

static void bind_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    static const struct zwp_primary_selection_device_manager_v1_interface impl = {
        .create_source = create_source, .get_device = get_device, .destroy = release,
    };
    static const struct wl_data_device_manager_interface regular = {
        .create_data_source = create_source, .get_data_device = get_device,
    };
    struct x12_selection *selection = data;
    struct wl_resource *resource = wl_resource_create(client, selection->primary ?
        &zwp_primary_selection_device_manager_v1_interface : &wl_data_device_manager_interface,
        version, id);
    if (resource) wl_resource_set_implementation(resource,
        selection->primary ? (const void *)&impl : &regular, selection, NULL);
    else wl_client_post_no_memory(client);
}

static bool init_channel(struct x12_server *server, struct x12_selection *selection, bool primary)
{
    selection->server = server;
    selection->primary = primary;
    wl_list_init(&selection->devices);
    wl_signal_init(&selection->changed);
    selection->focus.notify = focus_changed;
    wl_signal_add(&server->seat->keyboard_state.events.focus_change, &selection->focus);
    return wl_global_create(server->display, primary ?
        &zwp_primary_selection_device_manager_v1_interface : &wl_data_device_manager_interface,
        primary ? 1 : 3, selection, bind_manager) != NULL;
}

bool x12_selection_init(struct x12_server *server)
{
    return init_channel(server, &server->clipboard, false) &&
        init_channel(server, &server->primary, true);
}
