/* The nested compositor has its own seat. Forward descriptors directly so
 * neither the session nor X12 must buffer an entire image. */
struct nested_offer {
    struct wlr_data_source base;
    struct zwlr_data_control_offer_v1 *offer;
    struct x12_export *bridge;
    bool echo;
};

static void nested_receive(struct wlr_data_source *source, const char *mime, int fd)
{
    struct nested_offer *o = wl_container_of(source, o, base);
    zwlr_data_control_offer_v1_receive(o->offer, mime, fd);
    close(fd);
    x12_export_schedule(o->bridge);
}

static void nested_destroy(struct wlr_data_source *source)
{
    struct nested_offer *o = wl_container_of(source, o, base);
    zwlr_data_control_offer_v1_destroy(o->offer);
    free(o);
}

static const struct wlr_data_source_impl nested_impl = {
    .send = nested_receive, .destroy = nested_destroy,
};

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
    wlr_data_source_init(&o->base, &nested_impl);
    zwlr_data_control_offer_v1_add_listener(offer, &nested_offer_listener, o);
}

static void nested_send(void *data, struct zwlr_data_control_source_v1 *source,
                        const char *mime, int fd)
{
    struct x12_export *b = data;
    if (source != b->outgoing || !b->local->selection_source || !strcmp(mime, b->marker)) {
        close(fd);
        return;
    }
    wlr_data_source_send(b->local->selection_source, mime, fd);
}

static void nested_cancel(void *data, struct zwlr_data_control_source_v1 *source)
{
    struct x12_export *b = data;
    if (b->outgoing == source) b->outgoing = NULL;
    zwlr_data_control_source_v1_destroy(source);
}

static const struct zwlr_data_control_source_v1_listener nested_source_listener = {
    .send = nested_send, .cancelled = nested_cancel,
};

static void nested_publish(struct wl_listener *listener, void *data)
{
    (void)data;
    struct x12_export *b = wl_container_of(listener, b, local_change);
    struct wlr_data_source *src = b->local->selection_source;
    if (b->importing || !b->device || (src && src->impl == &nested_impl)) return;
    if (b->outgoing) zwlr_data_control_source_v1_destroy(b->outgoing);
    b->outgoing = NULL;
    if (src) {
        b->outgoing = zwlr_data_control_manager_v1_create_data_source(b->control);
        if (!b->outgoing) return;
        zwlr_data_control_source_v1_add_listener(b->outgoing, &nested_source_listener, b);
        char **mime;
        wl_array_for_each(mime, &src->mime_types)
            zwlr_data_control_source_v1_offer(b->outgoing, *mime);
        /* Data control sends us our own offers too. */
        zwlr_data_control_source_v1_offer(b->outgoing, b->marker);
    }
    zwlr_data_control_device_v1_set_selection(b->device, b->outgoing);
    x12_export_schedule(b);
}

static void nested_selection(void *data, struct zwlr_data_control_device_v1 *device,
                             struct zwlr_data_control_offer_v1 *offer)
{
    (void)device;
    struct x12_export *b = data;
    struct nested_offer *o = offer ? zwlr_data_control_offer_v1_get_user_data(offer) : NULL;
    if (o && o->echo) {
        wlr_data_source_destroy(&o->base);
        return;
    }
    struct wlr_data_source *current = b->local->selection_source;
    if (!o && (!current || current->impl != &nested_impl)) return;
    b->importing = true;
    wlr_seat_set_selection(b->local, o ? &o->base : NULL, wl_display_next_serial(b->local->display));
    b->importing = false;
}

static void nested_finished(void *data, struct zwlr_data_control_device_v1 *device)
{
    struct x12_export *b = data;
    if (b->local_change.link.next) {
        wl_list_remove(&b->local_change.link);
        b->local_change.link.next = NULL;
    }
    if (b->local->selection_source && b->local->selection_source->impl == &nested_impl)
        nested_selection(b, device, NULL);
    if (b->outgoing) nested_cancel(b, b->outgoing);
    if (device) zwlr_data_control_device_v1_destroy(device);
    b->device = NULL;
}

static const struct zwlr_data_control_device_v1_listener nested_device_listener = {
    .data_offer = nested_offer_new, .selection = nested_selection, .finished = nested_finished,
};

static void nested_clipboard_init(struct x12_export *b)
{
    if (!b->seat || !b->control || b->device) return;
    b->device = zwlr_data_control_manager_v1_get_data_device(b->control, b->seat);
    if (!b->device) return;
    snprintf(b->marker, sizeof(b->marker), "application/x-x12-selection-%ld", (long)getpid());
    zwlr_data_control_device_v1_add_listener(b->device, &nested_device_listener, b);
    b->local_change.notify = nested_publish;
    wl_signal_add(&b->local->events.set_selection, &b->local_change);
    if (b->local->selection_source) nested_publish(&b->local_change, NULL);
}
