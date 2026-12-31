/* Data control announces the MIME types before identifying the channel.
 * Keep the offer pending until selection or primary_selection claims it. */
struct nested_offer {
    struct wl_list link;
    struct wl_array types;
    union {
        struct wlr_data_source regular;
        struct x12_primary_source primary;
    };
    struct zwlr_data_control_offer_v1 *offer;
    struct x12_export *bridge;
    struct selection_channel *channel;
    bool echo;
};

static void nested_receive(struct nested_offer *o, const char *mime, int fd)
{
    zwlr_data_control_offer_v1_receive(o->offer, mime, fd);
    close(fd);
    x12_export_schedule(o->bridge);
}

static void nested_destroy(struct nested_offer *o)
{
    if (o->channel) o->channel->incoming = NULL;
    zwlr_data_control_offer_v1_destroy(o->offer);
    free(o);
}

static void nested_receive_regular(struct wlr_data_source *source, const char *mime, int fd)
{
    struct nested_offer *o = wl_container_of(source, o, regular);
    nested_receive(o, mime, fd);
}

static void nested_destroy_regular(struct wlr_data_source *source)
{
    struct nested_offer *o = wl_container_of(source, o, regular);
    nested_destroy(o);
}

static const struct wlr_data_source_impl nested_impl = {
    .send = nested_receive_regular, .destroy = nested_destroy_regular,
};

static void nested_receive_primary(struct x12_primary_source *source, const char *mime, int fd)
{
    struct nested_offer *o = wl_container_of(source, o, primary);
    nested_receive(o, mime, fd);
}

static void nested_destroy_primary(struct x12_primary_source *source)
{
    struct nested_offer *o = wl_container_of(source, o, primary);
    nested_destroy(o);
}

static void discard_pending(struct nested_offer *o)
{
    wl_list_remove(&o->link);
    char **type;
    wl_array_for_each(type, &o->types) free(*type);
    wl_array_release(&o->types);
    nested_destroy(o);
}

static void nested_type(void *data, struct zwlr_data_control_offer_v1 *offer, const char *mime)
{
    (void)offer;
    struct nested_offer *o = data;
    if (!strcmp(mime, o->bridge->marker)) {
        o->echo = true;
        return;
    }
    char *copy = strdup(mime);
    if (!copy) return;
    char **p = wl_array_add(&o->types, sizeof(*p));
    if (p) *p = copy;
    else free(copy);
}

static const struct zwlr_data_control_offer_v1_listener nested_offer_listener = {
    .offer = nested_type,
};

static void nested_offer_new(void *data, struct zwlr_data_control_device_v1 *device,
                             struct zwlr_data_control_offer_v1 *offer)
{
    (void)device;
    struct nested_offer *o = calloc(1, sizeof(*o));
    if (!o) {
        zwlr_data_control_offer_v1_destroy(offer);
        return;
    }
    o->bridge = data;
    o->offer = offer;
    wl_array_init(&o->types);
    wl_list_insert(&o->bridge->pending_offers, &o->link);
    zwlr_data_control_offer_v1_add_listener(offer, &nested_offer_listener, o);
}

static void nested_send(void *data, struct zwlr_data_control_source_v1 *source,
                        const char *mime, int fd)
{
    struct selection_channel *channel = data;
    struct x12_export *b = channel->bridge;
    if (source != channel->outgoing || !strcmp(mime, b->marker)) {
        close(fd);
        return;
    }
    if (channel == &b->primary) {
        struct x12_primary_source *src = b->local->primary.source;
        if (src) src->send(src, mime, fd);
        else close(fd);
    } else if (b->local->seat->selection_source) {
        wlr_data_source_send(b->local->seat->selection_source, mime, fd);
    } else close(fd);
}

static void nested_cancel(void *data, struct zwlr_data_control_source_v1 *source)
{
    struct selection_channel *channel = data;
    if (channel->outgoing == source) channel->outgoing = NULL;
    zwlr_data_control_source_v1_destroy(source);
}

static const struct zwlr_data_control_source_v1_listener nested_source_listener = {
    .send = nested_send, .cancelled = nested_cancel,
};

static void nested_publish(struct wl_listener *listener, void *data)
{
    (void)data;
    struct selection_channel *channel = wl_container_of(listener, channel, local_change);
    struct x12_export *b = channel->bridge;
    if (channel->importing || !b->device) return;
    struct wl_array *types = NULL;
    if (channel == &b->primary) {
        struct x12_primary_source *src = b->local->primary.source;
        if (src) types = &src->mime_types;
    } else {
        struct wlr_data_source *src = b->local->seat->selection_source;
        if (src) types = &src->mime_types;
    }
    if (channel->outgoing) nested_cancel(channel, channel->outgoing);
    if (types) {
        channel->outgoing = zwlr_data_control_manager_v1_create_data_source(b->control);
        if (!channel->outgoing) return;
        zwlr_data_control_source_v1_add_listener(channel->outgoing, &nested_source_listener, channel);
        char **mime;
        wl_array_for_each(mime, types)
            zwlr_data_control_source_v1_offer(channel->outgoing, *mime);
        zwlr_data_control_source_v1_offer(channel->outgoing, b->marker);
    }
    if (channel == &b->primary)
        zwlr_data_control_device_v1_set_primary_selection(b->device, channel->outgoing);
    else
        zwlr_data_control_device_v1_set_selection(b->device, channel->outgoing);
    x12_export_schedule(b);
}

static void nested_import(struct selection_channel *channel, struct zwlr_data_control_offer_v1 *offer)
{
    struct x12_export *b = channel->bridge;
    struct nested_offer *o = offer ? zwlr_data_control_offer_v1_get_user_data(offer) : NULL;
    if (o && o->echo) {
        discard_pending(o);
        return;
    }
    /* A remote clear can only revoke an owner imported from that channel. */
    bool primary = channel == &b->primary;
    if (!o && !channel->incoming) return;
    if (channel->outgoing) nested_cancel(channel, channel->outgoing);
    if (o) {
        wl_list_remove(&o->link);
        o->channel = channel;
        if (primary) {
            o->primary = (struct x12_primary_source){
                .mime_types = o->types, .send = nested_receive_primary, .destroy = nested_destroy_primary,
            };
        } else {
            wlr_data_source_init(&o->regular, &nested_impl);
            o->regular.mime_types = o->types;
        }
    }
    uint32_t serial = wl_display_next_serial(b->local->display);
    channel->importing = true;
    if (primary)
        x12_primary_set(&b->local->primary, o ? &o->primary : NULL, serial);
    else
        wlr_seat_set_selection(b->local->seat, o ? &o->regular : NULL, serial);
    /* Replacing a source releases the old offer synchronously. */
    channel->incoming = o;
    channel->importing = false;
}

static void nested_selection(void *data, struct zwlr_data_control_device_v1 *device,
                             struct zwlr_data_control_offer_v1 *offer)
{
    (void)device;
    struct x12_export *b = data;
    nested_import(&b->clipboard, offer);
}

static void nested_primary(void *data, struct zwlr_data_control_device_v1 *device,
                           struct zwlr_data_control_offer_v1 *offer)
{
    (void)device;
    struct x12_export *b = data;
    nested_import(&b->primary, offer);
}

static void finish_channel(struct selection_channel *channel)
{
    if (!channel->bridge) return;
    wl_list_remove(&channel->local_change.link);
    nested_import(channel, NULL);
    if (channel->outgoing) nested_cancel(channel, channel->outgoing);
    channel->bridge = NULL;
}

static void nested_finished(void *data, struct zwlr_data_control_device_v1 *device)
{
    struct x12_export *b = data;
    finish_channel(&b->clipboard);
    finish_channel(&b->primary);
    struct nested_offer *o, *next;
    wl_list_for_each_safe(o, next, &b->pending_offers, link) discard_pending(o);
    if (device) zwlr_data_control_device_v1_destroy(device);
    b->device = NULL;
}

static const struct zwlr_data_control_device_v1_listener nested_device_listener = {
    .data_offer = nested_offer_new, .selection = nested_selection, .finished = nested_finished,
    .primary_selection = nested_primary,
};

static void nested_clipboard_init(struct x12_export *b)
{
    if (!b->seat || !b->control || b->device) return;
    b->device = zwlr_data_control_manager_v1_get_data_device(b->control, b->seat);
    if (!b->device) return;
    snprintf(b->marker, sizeof(b->marker), "application/x-x12-selection-%ld", (long)getpid());
    zwlr_data_control_device_v1_add_listener(b->device, &nested_device_listener, b);
    b->clipboard.bridge = b;
    b->clipboard.local_change.notify = nested_publish;
    wl_signal_add(&b->local->seat->events.set_selection, &b->clipboard.local_change);
    if (b->local->seat->selection_source) nested_publish(&b->clipboard.local_change, NULL);
    if (zwlr_data_control_device_v1_get_version(b->device) >= 2) {
        b->primary.bridge = b;
        b->primary.local_change.notify = nested_publish;
        wl_signal_add(&b->local->primary.changed, &b->primary.local_change);
        if (b->local->primary.source) nested_publish(&b->primary.local_change, NULL);
    }
}
