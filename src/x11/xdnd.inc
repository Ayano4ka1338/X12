/* Translate Xdnd messages on managed Wayland windows. Selection payloads
 * use the same asynchronous pipe and INCR machinery as clipboard reads. */
static void xdnd_send(struct x11_window *recipient, const char *name, uint32_t peer,
                      uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    struct x11_client *client = recipient->owner;
    uint8_t *event = queue_event(client, ClientMessage | 128);
    if (!event) return;
    event[1] = 32;
    put32(client, event + 4, recipient->id);
    put32(client, event + 8, server_atom(client->server, name));
    put32(client, event + 12, peer);
    put32(client, event + 16, a);
    put32(client, event + 20, b);
    put32(client, event + 24, c);
    put32(client, event + 28, d);
}

static int xdnd_timeout(void *data)
{
    struct xdnd *d = data;
    x12_drag_complete(d->drag, false);
    return 0;
}

static bool xdnd_wait(struct x12_x11 *s, struct xdnd *d)
{
    d->timer = wl_event_loop_add_timer(s->loop, xdnd_timeout, d);
    return d->timer && wl_event_source_timer_update(d->timer, CLIP_TIMEOUT) == 0;
}

void x12_xdnd_end(struct x12_x11 *s, struct x12_drag *drag, bool success)
{
    if (!s || !s->clips) return;
    struct xdnd *d = &s->clips->xdnd;
    if (d->drag != drag) return;
    if (d->incoming) {
        if (d->dropped)
            xdnd_send(d->source, "XdndFinished", d->target->id, success,
                      success ? server_atom(s, "XdndActionCopy") : 0, 0, 0);
    } else {
        if (!d->dropped) xdnd_send(d->target, "XdndLeave", d->source->id, 0, 0, 0, 0);
        struct x11_property *types = x11_property_find(&d->source->properties,
                                                        server_atom(s, "XdndTypeList"));
        if (types) x11_property_remove(types);
    }
    if (d->timer) wl_event_source_remove(d->timer);
    *d = (struct xdnd){0};
}

void x12_xdnd_status(struct x12_x11 *s, struct x12_drag *drag, bool accepted)
{
    struct xdnd *d = &s->clips->xdnd;
    if (d->drag != drag || !d->incoming || d->dropped) return;
    d->accepted = accepted;
    xdnd_send(d->source, "XdndStatus", d->target->id, 2 | accepted, 0, 0,
              accepted ? server_atom(s, "XdndActionCopy") : 0);
}

static uint32_t xdnd_version(struct x11_window *window, uint32_t aware)
{
    struct x11_property *p = x11_property_find(&window->properties, aware);
    uint32_t version = 0;
    if (p && p->format == 32 && p->type == XA_ATOM && p->size >= 4)
        memcpy(&version, p->value, 4);
    return version > 5 ? 5 : version;
}

void x12_xdnd_motion(struct x12_x11 *s, struct x12_drag *drag,
                     struct wlr_surface *origin, struct x12_selection_source *source, uint32_t time)
{
    struct xdnd *d = &s->clips->xdnd;
    struct x12_server *server = s->compositor;
    if (d->drag && d->drag != drag) return;
    struct x11_window *target = NULL;
    uint32_t version = 0;
    if (source) {
        uint32_t aware = server_atom(s, "XdndAware");
        target = window_at_point(server, server->cursor.x, server->cursor.y);
        while (target && (version = xdnd_version(target, aware)) < 3)
            target = target->parent;
        if (target && target->wayland) target = NULL;
    }
    if (d->target && d->target != target) {
        x12_xdnd_end(s, drag, false);
        x12_drag_status(drag, false);
    }
    if (!target) return;
    if (!d->target) {
        struct x11_window *proxy = NULL, *candidate;
        wl_list_for_each(candidate, &s->windows, link) {
            if (candidate->wayland && candidate->wayland->surface == origin) {
                proxy = candidate;
                break;
            }
        }
        if (!proxy || s->selections[CLIP_DRAG].owner) return;
        uint32_t types[X11_MAX_ATOMS] = {0};
        size_t count = 0;
        char **mime;
        wl_array_for_each(mime, &source->mime_types) {
            uint32_t id = server_atom(s, *mime);
            if (id) types[count++] = id;
            if (count == X11_MAX_ATOMS) break;
        }
        if (!count) return;
        if (count > 3 && x11_property_change(&s->property_bytes, &proxy->properties, server_atom(s, "XdndTypeList"),
                XA_ATOM, 32, PropModeReplace, (const uint8_t *)types, count * 4) != Success) return;
        *d = (struct xdnd){.source = proxy, .target = target, .drag = drag, .version = version};
        d->exported = source;
        s->selections[CLIP_DRAG].time = time;
        xdnd_send(target, "XdndEnter", proxy->id, (version << 24) | (count > 3),
                  types[0], types[1], types[2]);
    }
    d->time = time;
    uint32_t pos = ((uint32_t)(uint16_t)(int)server->cursor.x << 16) |
                   (uint16_t)(int)server->cursor.y;
    xdnd_send(target, "XdndPosition", d->source->id, 0, pos, time, server_atom(s, "XdndActionCopy"));
}

bool x12_xdnd_drop(struct x12_x11 *s, struct x12_drag *drag)
{
    if (!s || !s->clips) return false;
    struct xdnd *d = &s->clips->xdnd;
    if (d->drag != drag || d->incoming || !d->accepted || !xdnd_wait(s, d)) return false;
    d->dropped = true;
    xdnd_send(d->target, "XdndDrop", d->source->id, 0, d->time, 0, 0);
    return true;
}

static bool xdnd_message(struct x11_client *sender, struct x11_window *proxy, const uint8_t *event)
{
    struct x12_x11 *s = sender->server;
    struct xdnd *d = &s->clips->xdnd;
    uint32_t type = get32(sender, event + 8);
    uint32_t peer = get32(sender, event + 12), flags = get32(sender, event + 16);
    if (get32(sender, event + 4) != proxy->id) return false;
    if (d->drag && !d->incoming && d->source == proxy &&
        d->target->id == peer && d->target->owner == sender) {
        if (type == server_atom(s, "XdndStatus") && !d->dropped) {
            bool accepted = (flags & 1) && get32(sender, event + 28) == server_atom(s, "XdndActionCopy");
            if (accepted != d->accepted) x12_drag_status(d->drag, accepted);
            d->accepted = accepted;
            return true;
        }
        if (type == server_atom(s, "XdndFinished") && d->dropped) {
            x12_drag_complete(d->drag, d->version < 5 || (flags & 1));
            return true;
        }
    }

    struct x11_window *owner = s->selections[CLIP_DRAG].owner;
    if (!owner || owner->owner != sender || owner->id != peer) return false;
    if (type == server_atom(s, "XdndEnter")) {
        uint32_t version = flags >> 24;
        if (version < 3 || d->drag || s->compositor->drag) return true;
        uint32_t types[] = {get32(sender, event + 20), get32(sender, event + 24),
                            get32(sender, event + 28)};
        struct x11_property *list = NULL;
        if (flags & 1) {
            list = x11_property_find(&owner->properties, server_atom(s, "XdndTypeList"));
            if (!list || list->format != 32 || list->type != XA_ATOM ||
                list->size > X11_MAX_ATOMS * 4) return true;
        }
        struct x12_selection_source *data = clip_source(&s->clips->channels[CLIP_DRAG],
            list ? list->value : (const uint8_t *)types, list ? list->size : sizeof(types));
        if (!data) return true;
        struct x12_drag *drag = x12_drag_import(s->compositor, data);
        if (!drag) return true;
        *d = (struct xdnd){.drag = drag, .source = owner, .target = proxy,
                           .incoming = true, .version = version};
        return true;
    }
    if (!d->incoming || d->source != owner || d->target != proxy || d->dropped) return false;
    if (type == server_atom(s, "XdndLeave")) {
        x12_drag_complete(d->drag, false);
    } else if (type == server_atom(s, "XdndPosition")) {
        uint32_t pos = get32(sender, event + 20);
        int x, y;
        if (!window_origin(proxy, &x, &y)) return true;
        x12_drag_position(d->drag, proxy->wayland->surface, (int16_t)(pos >> 16) - x,
                          (int16_t)pos - y, get32(sender, event + 24));
    } else if (type == server_atom(s, "XdndDrop")) {
        d->dropped = true;
        if (xdnd_wait(s, d)) x12_drag_drop(d->drag);
        else x12_drag_complete(d->drag, false);
    } else return false;
    return true;
}
