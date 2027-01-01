/* A pointer drag owns the implicit button grab until release. A successful
 * drop keeps only the offer and its source alive for asynchronous reads. */
struct x12_drag {
    struct x12_server *server;
    struct source *source;
    struct x12_selection_source *data;
    struct device *target;
    struct wlr_surface *origin, *surface;
    struct wl_resource *offer;
    struct wl_listener origin_unmap, target_unmap, icon_destroy, icon_commit;
    int64_t dx, dy;
    uint32_t action, serial;
    bool accepted, dropped, imported;
};

enum {
    COPY = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
    MOVE = WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE,
    ASK = WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK,
    ACTIONS = COPY | MOVE | ASK,
};

static void source_actions(struct wl_client *client, struct wl_resource *resource, uint32_t actions)
{
    (void)client;
    struct source *src = wl_resource_get_user_data(resource);
    if (!src) return;
    if (src->actions_set || src->drag || src->selection->source == &src->base) {
        wl_resource_post_error(resource, WL_DATA_SOURCE_ERROR_INVALID_SOURCE, "source already in use");
        return;
    }
    if (actions & ~ACTIONS) {
        wl_resource_post_error(resource, WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK, "invalid drag actions");
        return;
    }
    src->actions_set = true;
    src->actions = actions;
}

static void drag_leave(struct x12_drag *drag, bool notify)
{
    if (!drag->target) return;
    if (notify) wl_data_device_send_leave(drag->target->resource);
    if (drag->source && drag->source->resource) {
        struct wl_resource *source = drag->source->resource;
        if (drag->accepted) wl_data_source_send_target(source, NULL);
        if (drag->action && wl_resource_get_version(source) >= 3)
            wl_data_source_send_action(source, WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
    }
    wl_list_remove(&drag->target_unmap.link);
    if (drag->offer) wl_resource_set_user_data(drag->offer, NULL);
    drag->target->target_drag = NULL;
    drag->surface = NULL;
    drag->target = NULL;
    drag->offer = NULL;
    drag->accepted = false;
    drag->action = 0;
}

static void icon_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_drag *drag = wl_container_of(listener, drag, icon_destroy);
    wl_list_remove(&drag->icon_commit.link);
    wl_list_remove(&drag->icon_destroy.link);
    drag->server->drag_icon = NULL;
}

static void position_icon(struct x12_drag *drag)
{
    struct x12_server *server = drag->server;
    if (server->drag_icon)
        wlr_scene_node_set_position(server->drag_icon, (int)server->cursor.x + drag->dx,
                                    (int)server->cursor.y + drag->dy);
}

static void icon_committed(struct wl_listener *listener, void *data)
{
    struct x12_drag *drag = wl_container_of(listener, drag, icon_commit);
    struct wlr_surface *surface = data;
    drag->dx += surface->current.dx;
    drag->dy += surface->current.dy;
    if (surface->buffer) x12_surface_set_mapped(surface, true);
    position_icon(drag);
}

static void detach_drag(struct x12_drag *drag)
{
    drag->server->drag = NULL;
    wl_list_remove(&drag->origin_unmap.link);
    if (drag->server->drag_icon) wlr_scene_node_destroy(drag->server->drag_icon);
}

static void drag_destroy(struct x12_drag *drag)
{
    if (!drag->dropped) {
        if (!drag->imported) detach_drag(drag);
        drag_leave(drag, true);
    }
    if (drag->offer) wl_resource_set_user_data(drag->offer, NULL);
    if (drag->data) dispose(drag->data);
    free(drag);
}

static void drag_cancel(struct x12_drag *drag)
{
    x12_xdnd_end(drag->server->x11, drag, false);
    drag_destroy(drag);
}

static void drag_finished(struct x12_drag *drag)
{
    x12_xdnd_end(drag->server->x11, drag, true);
    if (drag->imported) {
        drag_destroy(drag);
        return;
    }
    struct wl_resource *src = drag->source->resource;
    if (wl_resource_get_version(src) >= 3) wl_data_source_send_dnd_finished(src);
    wl_resource_set_user_data(src, NULL);
    drag->source->resource = NULL;
    drag_destroy(drag);
}

static void drag_offer_destroyed(struct wl_resource *resource)
{
    struct x12_drag *drag = wl_resource_get_user_data(resource);
    if (!drag) return;
    drag->offer = NULL;
    if (drag->dropped) {
        if (wl_resource_get_version(resource) < 3) drag_finished(drag);
        else drag_cancel(drag);
    }
}

static void drag_accept(struct wl_client *client, struct wl_resource *resource,
                        uint32_t serial, const char *mime)
{
    (void)client;
    struct x12_drag *drag = wl_resource_get_user_data(resource);
    if (!drag || drag->dropped || serial != drag->serial) return;
    drag->accepted = mime && offered(drag->data, mime);
    if (drag->imported)
        x12_xdnd_status(drag->server->x11, drag, drag->accepted && drag->action);
    else
        wl_data_source_send_target(drag->source->resource, drag->accepted ? mime : NULL);
}

static void drag_receive(struct wl_client *client, struct wl_resource *resource,
                         const char *mime, int fd)
{
    (void)client;
    struct x12_drag *drag = wl_resource_get_user_data(resource);
    if (drag && offered(drag->data, mime))
        drag->data->send(drag->data, mime, fd);
    else close(fd);
}

static void drag_finish(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    struct x12_drag *drag = wl_resource_get_user_data(resource);
    if (!drag) return;
    if (!drag->dropped || !drag->action || drag->action == ASK) {
        wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_FINISH, "unfinished drag");
        return;
    }
    drag_finished(drag);
}

static void drag_actions(struct wl_client *client, struct wl_resource *resource,
                         uint32_t actions, uint32_t preferred)
{
    (void)client;
    struct x12_drag *drag = wl_resource_get_user_data(resource);
    if (!drag) return;
    if (actions & ~ACTIONS) {
        wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_ACTION_MASK, "invalid drag actions");
        return;
    }
    if ((preferred & ~actions) || (preferred & (preferred - 1))) {
        wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_ACTION, "invalid preferred action");
        return;
    }
    if (drag->dropped && drag->action != ASK) return;
    uint32_t common = (drag->imported ? COPY : drag->source->actions) & actions;
    uint32_t chosen = (preferred & common) ? preferred : common & -common;
    if (drag->action == chosen) return;
    drag->action = chosen;
    if (wl_resource_get_version(resource) >= 3) wl_data_offer_send_action(resource, chosen);
    if (drag->imported) {
        if (drag->accepted) x12_xdnd_status(drag->server->x11, drag, chosen != 0);
    } else {
        struct wl_resource *src = drag->source->resource;
        if (wl_resource_get_version(src) >= 3) wl_data_source_send_action(src, chosen);
    }
}

static void target_unmapped(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_drag *drag = wl_container_of(listener, drag, target_unmap);
    drag_leave(drag, true);
}

static void origin_unmapped(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_drag *drag = wl_container_of(listener, drag, origin_unmap);
    drag_cancel(drag);
}

static void drag_enter(struct x12_drag *drag, struct wlr_surface *surface, double sx, double sy)
{
    static const struct wl_data_offer_interface impl = {
        .accept = drag_accept, .receive = drag_receive, .destroy = release,
        .finish = drag_finish, .set_actions = drag_actions,
    };
    struct wl_client *client = wl_resource_get_client(surface->resource);
    if (!drag->data && client != wl_resource_get_client(drag->origin->resource)) return;
    struct device *device;
    wl_list_for_each(device, &drag->server->clipboard.devices, link) {
        if (wl_resource_get_client(device->resource) != client) continue;
        int version = wl_resource_get_version(device->resource);
        if (device->target_drag) continue;
        if (drag->data) {
            drag->offer = wl_resource_create(client, &wl_data_offer_interface, version, 0);
            if (!drag->offer) {
                wl_client_post_no_memory(client);
                return;
            }
            wl_resource_set_implementation(drag->offer, &impl, drag, drag_offer_destroyed);
            wl_data_device_send_data_offer(device->resource, drag->offer);
            char **mime;
            wl_array_for_each(mime, &drag->data->mime_types)
                wl_data_offer_send_offer(drag->offer, *mime);
            if (version >= 3)
                wl_data_offer_send_source_actions(drag->offer, drag->imported ? COPY : drag->source->actions);
            else
                drag_actions(client, drag->offer, COPY, COPY);
        }
        device->target_drag = drag;
        drag->target = device;
        drag->surface = surface;
        drag->target_unmap.notify = target_unmapped;
        wl_signal_add(&surface->events.unmap, &drag->target_unmap);
        drag->serial = wl_display_next_serial(drag->server->display);
        wl_data_device_send_enter(device->resource, drag->serial, surface->resource,
                                  wl_fixed_from_double(sx), wl_fixed_from_double(sy), drag->offer);
        break;
    }
}

void x12_drag_motion(struct x12_server *server, struct wlr_surface *surface,
                     double sx, double sy, uint32_t time)
{
    struct x12_drag *drag = server->drag;
    position_icon(drag);
    if (drag->source && (drag->source->actions & COPY) && server->x11)
        x12_xdnd_motion(server->x11, drag, drag->origin, surface ? NULL : drag->data, time);
    x12_drag_position(drag, surface, sx, sy, time);
}

struct x12_drag *x12_drag_import(struct x12_server *server, struct x12_selection_source *data)
{
    struct x12_drag *drag = calloc(1, sizeof(*drag));
    if (drag) {
        drag->server = server;
        drag->data = data;
        drag->imported = true;
    } else dispose(data);
    return drag;
}

void x12_drag_position(struct x12_drag *drag, struct wlr_surface *surface,
                       double sx, double sy, uint32_t time)
{
    if (surface != drag->surface) {
        drag_leave(drag, true);
        if (surface && surface->mapped) drag_enter(drag, surface, sx, sy);
    }
    if (drag->target)
        wl_data_device_send_motion(drag->target->resource, time,
                                   wl_fixed_from_double(sx), wl_fixed_from_double(sy));
}

void x12_drag_end(struct x12_server *server, bool drop)
{
    struct x12_drag *drag = server->drag;
    if (!drag) return;
    if (drop) x12_drag_drop(drag);
    else drag_cancel(drag);
}

void x12_drag_status(struct x12_drag *drag, bool accepted)
{
    struct wl_resource *src = drag->source->resource;
    drag->action = accepted ? COPY : 0;
    if (wl_resource_get_version(src) >= 3) wl_data_source_send_action(src, drag->action);
}

void x12_drag_complete(struct x12_drag *drag, bool success)
{
    if (success && drag->dropped) drag_finished(drag);
    else drag_cancel(drag);
}

void x12_drag_drop(struct x12_drag *drag)
{
    if (drag->target && (!drag->data || (drag->offer && drag->action &&
            (drag->accepted || wl_resource_get_version(drag->offer) < 3)))) {
        wl_data_device_send_drop(drag->target->resource);
        wl_list_remove(&drag->target_unmap.link);
        drag->target->target_drag = NULL;
        drag->target = NULL;
    } else if (drag->imported || !x12_xdnd_drop(drag->server->x11, drag)) {
        drag_cancel(drag);
        return;
    }
    if (!drag->imported) detach_drag(drag);
    drag->surface = drag->origin = NULL;
    drag->dropped = true;
    if (!drag->data) free(drag);
    else if (drag->source && wl_resource_get_version(drag->source->resource) >= 3)
        wl_data_source_send_dnd_drop_performed(drag->source->resource);
}

static void start_drag(struct wl_client *client, struct wl_resource *resource,
                       struct wl_resource *owner, struct wl_resource *origin,
                       struct wl_resource *icon, uint32_t serial)
{
    static const struct wlr_surface_role role = {.name = "wl_data_device-icon", .no_object = true};
    struct device *device = wl_resource_get_user_data(resource);
    struct x12_server *server = device->selection->server;
    struct wlr_seat_pointer_state *pointer = &server->seat->pointer_state;
    struct source *source = owner ? wl_resource_get_user_data(owner) : NULL;
    if (owner && (!source || source->drag || &source->base == device->selection->source)) {
        wl_resource_post_error(resource, WL_DATA_DEVICE_ERROR_USED_SOURCE, "source already used");
        return;
    }
    struct wlr_surface *surface = wl_resource_get_user_data(origin);
    if (server->drag || !pointer->grab_button || pointer->focused_surface != surface ||
        pointer->grab_serial != serial || !surface->mapped) return;
    struct wlr_surface *image = icon ? wl_resource_get_user_data(icon) : NULL;
    if (image && !wlr_surface_set_role(image, &role, resource, WL_DATA_DEVICE_ERROR_ROLE)) return;
    struct x12_drag *drag = calloc(1, sizeof(*drag));
    if (!drag) {
        wl_client_post_no_memory(client);
        return;
    }
    server->drag = drag;
    drag->server = server;
    drag->origin = surface;
    drag->source = source;
    drag->origin_unmap.notify = origin_unmapped;
    wl_signal_add(&surface->events.unmap, &drag->origin_unmap);
    if (source) {
        drag->data = &source->base;
        source->drag = drag;
        if (!source->actions_set) source->actions = COPY;
    }
    if (image) {
        struct wlr_scene_tree *tree = wlr_scene_subsurface_tree_create(&server->scene->tree, image);
        if (!tree) {
            drag_cancel(drag);
            wl_client_post_no_memory(client);
            return;
        }
        server->drag_icon = &tree->node;
        drag->icon_destroy.notify = icon_destroyed;
        drag->icon_commit.notify = icon_committed;
        wl_signal_add(&tree->node.events.destroy, &drag->icon_destroy);
        wl_signal_add(&image->events.commit, &drag->icon_commit);
        if (image->buffer) x12_surface_set_mapped(image, true);
    }
    x12_seat_pointer_focus(server->seat, NULL, 0, 0);
    x12_pointer_motion(server, pointer->grab_time);
}
