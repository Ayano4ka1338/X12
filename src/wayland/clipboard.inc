/* Data control announces the MIME types before identifying the channel.
 * Keep the offer pending until selection or primary_selection claims it. */
struct nested_offer {
    struct wl_list link;
    struct x12_selection_source base;
    struct zwlr_data_control_offer_v1 *offer;
    struct x12_export *bridge;
    struct selection_channel *channel;
    bool echo;
};

static void nested_receive(struct x12_selection_source *base, const char *mime, int fd)
{
    struct nested_offer *o = wl_container_of(base, o, base);
    zwlr_data_control_offer_v1_receive(o->offer, mime, fd);
    close(fd);
    x12_export_schedule(o->bridge);
}

static void nested_destroy(struct x12_selection_source *base)
{
    struct nested_offer *o = wl_container_of(base, o, base);
    if (o->channel) o->channel->incoming = NULL;
    zwlr_data_control_offer_v1_destroy(o->offer);
    free(o);
}

static void discard_pending(struct nested_offer *o)
{
    wl_list_remove(&o->link);
    char **type;
    wl_array_for_each(type, &o->base.mime_types) free(*type);
    wl_array_release(&o->base.mime_types);
    nested_destroy(&o->base);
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
    char **p = wl_array_add(&o->base.mime_types, sizeof(*p));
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
    wl_array_init(&o->base.mime_types);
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
    struct x12_selection_source *src = channel->selection->source;
    if (src) src->send(src, mime, fd);
    else close(fd);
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
    struct x12_selection_source *src = channel->selection->source;
    if (channel->outgoing) nested_cancel(channel, channel->outgoing);
    if (src) {
        channel->outgoing = zwlr_data_control_manager_v1_create_data_source(b->control);
        if (!channel->outgoing) return;
        zwlr_data_control_source_v1_add_listener(channel->outgoing, &nested_source_listener, channel);
        char **mime;
        wl_array_for_each(mime, &src->mime_types)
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
    if (!o && !channel->incoming) return;
    if (channel->outgoing) nested_cancel(channel, channel->outgoing);
    if (o) {
        wl_list_remove(&o->link);
        o->channel = channel;
        o->base.send = nested_receive;
        o->base.destroy = nested_destroy;
    }
    uint32_t serial = wl_display_next_serial(b->local->display);
    channel->importing = true;
    x12_selection_set(channel->selection, o ? &o->base : NULL, serial);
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
    b->clipboard.selection = &b->local->clipboard;
    b->clipboard.local_change.notify = nested_publish;
    wl_signal_add(&b->local->clipboard.changed, &b->clipboard.local_change);
    if (b->local->clipboard.source) nested_publish(&b->clipboard.local_change, NULL);
    if (zwlr_data_control_device_v1_get_version(b->device) >= 2) {
        b->primary.bridge = b;
        b->primary.selection = &b->local->primary;
        b->primary.local_change.notify = nested_publish;
        wl_signal_add(&b->local->primary.changed, &b->primary.local_change);
        if (b->local->primary.source) nested_publish(&b->primary.local_change, NULL);
    }
}
