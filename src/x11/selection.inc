/* Included by server.c to use the native X11 event and property primitives.
 * Root is the server-owned requestor. Each outstanding conversion has its
 * own property. For INCR, deleting a property acknowledges exactly one chunk. */
#include <X11/Xatom.h>
#include <fcntl.h>
#include <signal.h>

enum { CLIP_SLOTS = 16, CLIP_CHUNK = 65536, CLIP_TIMEOUT = 15000 };

struct clipboard {
    struct x12_x11 *server;
    struct x11_selection *entry;
    struct wl_listener changed;
    uint32_t targets, incr, timestamp, utf8;
    struct x12_selection *selection;
    bool publishing;
};

struct conversion {
    struct clipboard *clip;
    struct x11_client *client;
    uint32_t window, target, property, time;
    struct wl_event_source *io, *timer;
    int fd;
    bool from_x, incremental;
    uint8_t *bytes;
    size_t size, offset;
};

enum { CLIP_REGULAR, CLIP_PRIMARY, CLIP_DRAG, CLIP_CHANNELS };

struct xdnd {
    struct x12_drag *drag;
    struct x12_selection_source *exported;
    struct x11_window *source, *target;
    struct wl_event_source *timer;
    uint32_t version, time;
    bool incoming, accepted, dropped;
};

struct clip_state {
    struct clipboard channels[CLIP_CHANNELS];
    struct xdnd xdnd;
    struct conversion slots[CLIP_SLOTS];
    unsigned next;
};

static struct x12_selection_source *clip_current(struct clipboard *c)
{
    /* XdndSelection borrows the drag's source only while over an X11 target. */
    return c->selection ? c->selection->source : c->server->clips->xdnd.exported;
}

static struct wl_array *clip_types(struct clipboard *c)
{
    struct x12_selection_source *source = clip_current(c);
    return source ? &source->mime_types : NULL;
}

static void clip_notify(struct conversion *t, bool ok)
{
    uint8_t *out = queue_event(t->client, SelectionNotify);
    if (!out) return;
    put32(t->client, out + 4, t->time);
    put32(t->client, out + 8, t->window);
    put32(t->client, out + 12, t->clip->entry->atom);
    put32(t->client, out + 16, t->target);
    put32(t->client, out + 20, ok ? t->property : None);
}

static void clip_finish(struct conversion *t)
{
    if (t->io) wl_event_source_remove(t->io);
    if (t->timer) wl_event_source_remove(t->timer);
    if (t->fd >= 0) close(t->fd);
    free(t->bytes);
    *t = (struct conversion){0};
}

static int clip_timeout(void *data)
{
    struct conversion *t = data;
    if (!t->from_x && !t->incremental) clip_notify(t, false);
    clip_finish(t);
    return 0;
}

static struct conversion *clip_start(struct clipboard *c, struct x11_client *client)
{
    struct clip_state *state = c->server->clips;
    for (unsigned i = 0; i < CLIP_SLOTS; i++) {
        struct conversion *t = &state->slots[state->next++ % CLIP_SLOTS];
        if (t->clip) continue;
        t->timer = wl_event_loop_add_timer(c->server->loop, clip_timeout, t);
        if (!t->timer) return NULL;
        wl_event_source_timer_update(t->timer, CLIP_TIMEOUT);
        t->clip = c;
        t->client = client;
        t->fd = -1;
        return t;
    }
    return NULL;
}

static void clip_request(struct clipboard *c, uint32_t target, int fd)
{
    struct x11_client *owner = c->entry->client;
    struct conversion *t = owner ? clip_start(c, owner) : NULL;
    if (!t) {
        if (fd >= 0) close(fd);
        return;
    }
    t->from_x = true;
    t->target = target;
    t->fd = fd;
    char name[40];
    snprintf(name, sizeof(name), "_X12_SELECTION_%td", t - c->server->clips->slots);
    t->property = server_atom(c->server, name);
    if (!t->property || (fd >= 0 && fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0)) {
        clip_finish(t);
        return;
    }
    struct x11_property *old = x11_property_find(&c->server->root_properties, t->property);
    if (old) x11_property_remove(old);
    uint8_t *out = queue_event(owner, SelectionRequest);
    if (!out) {
        clip_finish(t);
        return;
    }
    put32(owner, out + 4, c->entry->time);
    put32(owner, out + 8, c->entry->owner->id);
    put32(owner, out + 12, X11_ROOT);
    put32(owner, out + 16, c->entry->atom);
    put32(owner, out + 20, target);
    put32(owner, out + 24, t->property);
}

struct x_source {
    struct clipboard *clip;
    struct x12_selection_source base;
    uint32_t text;
};

static void clip_send(struct x12_selection_source *base, const char *mime, int fd)
{
    struct x_source *x = wl_container_of(base, x, base);
    uint32_t target = x->text && (!strcmp(mime, "text/plain;charset=utf-8") ||
        !strcmp(mime, "text/plain")) ? x->text : server_atom(x->clip->server, mime);
    clip_request(x->clip, target, fd);
}

static void clip_source_destroy(struct x12_selection_source *base)
{
    struct x_source *x = wl_container_of(base, x, base);
    free(x);
}

static void clip_add_type(struct wl_array *types, const char *name)
{
    char **p;
    wl_array_for_each(p, types)
        if (!strcmp(*p, name)) return;
    char *copy = strdup(name);
    if (!copy) return;
    p = wl_array_add(types, sizeof(*p));
    if (p) *p = copy;
    else free(copy);
}

static struct x12_selection_source *clip_source(struct clipboard *c, const uint8_t *atoms, size_t size)
{
    struct x_source *x = calloc(1, sizeof(*x));
    if (x) {
        x->clip = c;
        x->base.send = clip_send;
        x->base.destroy = clip_source_destroy;
        struct wl_array *types = &x->base.mime_types;
        wl_array_init(types);
        for (size_t i = 0; i + 4 <= size; i += 4) {
            uint32_t id;
            memcpy(&id, atoms + i, 4);
            size_t len;
            const char *name = x11_atom_name(&c->server->atoms, id, &len);
            if (!name || strlen(name) != len) continue;
            if (id == c->utf8) x->text = id;
            if (strchr(name, '/')) clip_add_type(types, name);
        }
        if (x->text) {
            clip_add_type(types, "text/plain;charset=utf-8");
            clip_add_type(types, "text/plain");
        }
    }
    return x ? &x->base : NULL;
}

static void clip_publish(struct clipboard *c, struct x11_property *targets)
{
    struct x12_selection_source *source = targets ? clip_source(c, targets->value, targets->size) : NULL;
    struct x12_server *server = c->server->compositor;
    uint32_t serial = wl_display_next_serial(server->display);
    c->publishing = true;
    x12_selection_set(c->selection, source, serial);
    c->publishing = false;
}

static int clip_write(int fd, uint32_t mask, void *data)
{
    struct conversion *t = data;
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        clip_finish(t);
        return 0;
    }
    /* A cancelled paste can close a pipe between poll and write. */
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &set, &old);
    ssize_t n = write(fd, t->bytes + t->offset, t->size - t->offset);
    int error = errno;
    if (n < 0 && error == EPIPE && !sigismember(&old, SIGPIPE))
        sigtimedwait(&set, NULL, &(struct timespec){0});
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (n < 0 && (error == EAGAIN || error == EINTR)) n = 0;
    if (n < 0) {
        clip_finish(t);
        return 0;
    }
    t->offset += n;
    if (t->offset < t->size) {
        if (!t->io)
            t->io = wl_event_loop_add_fd(t->clip->server->loop, fd, WL_EVENT_WRITABLE, clip_write, t);
        if (!t->io) clip_finish(t);
        return 0;
    }
    if (!t->incremental) {
        clip_finish(t);
        return 0;
    }
    if (t->io) wl_event_source_remove(t->io);
    t->io = NULL;
    free(t->bytes);
    t->bytes = NULL;
    t->offset = t->size = 0;
    property_notify(t->clip->server, NULL, t->property, PropertyDelete);
    return 0;
}

static void clip_receive(struct conversion *t)
{
    struct clipboard *c = t->clip;
    struct x11_property *p = x11_property_find(&c->server->root_properties, t->property);
    if (!p) {
        clip_finish(t);
        return;
    }
    wl_list_remove(&p->link);
    wl_event_source_timer_update(t->timer, CLIP_TIMEOUT);
    if (t->target == c->targets) {
        if (p->format == 32 && p->type == XA_ATOM) clip_publish(c, p);
    } else if (p->type == c->incr && !t->incremental) {
        t->incremental = true;
        free(p);
        property_notify(c->server, NULL, t->property, PropertyDelete);
        return;
    } else if (p->format == 8 && p->size) {
        t->bytes = (uint8_t *)p;
        t->offset = offsetof(struct x11_property, value);
        t->size = t->offset + p->size;
        clip_write(t->fd, 0, t);
        return;
    }
    free(p);
    clip_finish(t);
}

static void clip_reply(struct x11_client *client, const uint8_t *event)
{
    struct clip_state *state = client->server->clips;
    uint32_t prop = get32(client, event + 20);
    for (unsigned i = 0; i < CLIP_SLOTS; i++) {
        struct conversion *t = &state->slots[i];
        if (t->client != client || !t->from_x || t->incremental || t->bytes ||
            t->clip->entry->atom != get32(client, event + 12) ||
            t->target != get32(client, event + 16) || (prop && prop != t->property)) continue;
        if (prop) clip_receive(t);
        else clip_finish(t);
        return;
    }
}

static bool clip_put(struct conversion *t, uint32_t type, uint8_t format,
                     const void *value, size_t size)
{
    struct x12_x11 *s = t->clip->server;
    struct x11_window *w = find_window(s, t->window);
    if (!w || x11_property_change(&s->property_bytes, &w->properties, t->property, type, format,
            PropModeReplace, value, size) != Success) return false;
    property_notify(s, w, t->property, PropertyNewValue);
    return true;
}

static int clip_read(int fd, uint32_t mask, void *data)
{
    (void)mask;
    struct conversion *t = data;
    ssize_t n = read(fd, t->bytes + t->size, CLIP_CHUNK - t->size);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n < 0) return clip_timeout(t);
    wl_event_source_timer_update(t->timer, CLIP_TIMEOUT);
    t->size += n;
    if (n && t->size < CLIP_CHUNK) return 0;
    wl_event_source_remove(t->io);
    t->io = NULL;
    if (!t->incremental && n) {
        uint32_t lower_bound = t->size;
        if (!clip_put(t, t->clip->incr, 32, &lower_bound, 4)) return clip_timeout(t);
        clip_notify(t, true);
        t->incremental = true;
        return 0;
    }
    bool ok = clip_put(t, t->target, 8, t->bytes, t->size);
    if (!t->incremental) clip_notify(t, ok);
    if (!ok || !t->incremental || !t->size) clip_finish(t);
    else t->size = 0;
    return 0;
}

static void clip_property(struct x12_x11 *s, struct x11_window *w, uint32_t atom,
                          uint8_t state, struct x11_client *writer)
{
    if (!s->clips) return;
    for (unsigned i = 0; i < CLIP_SLOTS; i++) {
        struct conversion *t = &s->clips->slots[i];
        if (!t->incremental || t->property != atom || t->io) continue;
        if (!w && t->from_x && writer == t->client && state == PropertyNewValue)
            clip_receive(t);
        if (w && !t->from_x && w->id == t->window && state == PropertyDelete) {
            if (t->size) {
                if (!clip_put(t, t->target, 8, t->bytes, t->size)) clip_finish(t);
                else t->size = 0;
            } else {
                t->io = wl_event_loop_add_fd(s->loop, t->fd, WL_EVENT_READABLE, clip_read, t);
                if (!t->io) clip_finish(t);
            }
        }
    }
}

static bool clip_convert(struct x11_client *client, uint32_t selection, uint32_t window,
                         uint32_t target, uint32_t property, uint32_t time)
{
    struct x12_x11 *s = client->server;
    struct clipboard *c = &s->clips->channels[selection == XA_PRIMARY];
    if (selection == s->selections[CLIP_DRAG].atom) {
        struct xdnd *d = &s->clips->xdnd;
        if (!d->target || d->incoming || d->target->owner != client) return false;
        c = &s->clips->channels[CLIP_DRAG];
    }
    if (selection != c->entry->atom || c->entry->owner) return false;
    struct wl_array *types = clip_types(c);
    if (!types) return false;
    struct conversion request = {.clip = c, .client = client, .target = target,
        .window = window, .property = property ? property : target, .time = time};
    if (target == c->timestamp) {
        clip_notify(&request, clip_put(&request, XA_INTEGER, 32, &c->entry->time, 4));
        return true;
    }
    uint32_t ids[X11_MAX_ATOMS + XA_LAST_PREDEFINED + 3] = {c->targets, c->timestamp};
    size_t count = 2;
    const char *mime = NULL, *text = NULL;
    char **p;
    wl_array_for_each(p, types) {
        if (!strcmp(*p, "text/plain;charset=utf-8") || (!text && !strcmp(*p, "text/plain")))
            text = *p;
        if (!strchr(*p, '/')) continue;
        uint32_t id = server_atom(s, *p);
        if (!id) continue;
        if (count < sizeof(ids) / sizeof(*ids) - 1) ids[count++] = id;
        if (target == id) mime = *p;
    }
    if (text) {
        ids[count++] = c->utf8;
        if (target == c->utf8) mime = text;
    }
    if (target == c->targets) {
        clip_notify(&request, clip_put(&request, XA_ATOM, 32, ids, count * 4));
        return true;
    }
    int fds[2];
    if (!mime || pipe2(fds, O_CLOEXEC) < 0) return false;
    struct conversion *t = clip_start(c, client);
    if (!t) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    request.timer = t->timer;
    *t = request;
    t->fd = fds[0];
    t->bytes = malloc(CLIP_CHUNK);
    t->io = wl_event_loop_add_fd(s->loop, t->fd, WL_EVENT_READABLE, clip_read, t);
    if (!t->bytes || !t->io || fcntl(t->fd, F_SETFL, O_NONBLOCK) < 0) {
        close(fds[1]);
        clip_finish(t);
        return false;
    }
    struct x12_selection_source *source = clip_current(c);
    source->send(source, mime, fds[1]);
    return true;
}

static void clip_cancel_x(struct clipboard *c)
{
    for (unsigned i = 0; i < CLIP_SLOTS; i++) {
        struct conversion *t = &c->server->clips->slots[i];
        if (t->clip == c && t->from_x) clip_finish(t);
    }
}

static void clip_owner_changed(struct x12_x11 *s, struct x11_selection *entry)
{
    if (!s->clips) return;
    if (entry == &s->selections[CLIP_DRAG]) {
        struct xdnd *d = &s->clips->xdnd;
        if (d->drag) x12_drag_complete(d->drag, false);
        clip_cancel_x(&s->clips->channels[CLIP_DRAG]);
        return;
    }
    struct clipboard *c = &s->clips->channels[entry->atom == XA_PRIMARY];
    if (c->entry != entry) return;
    clip_cancel_x(c);
    if (clip_types(c)) clip_publish(c, NULL);
    if (entry->owner) clip_request(c, c->targets, -1);
}

static void clip_seat_changed(struct wl_listener *listener, void *data)
{
    (void)data;
    struct clipboard *c = wl_container_of(listener, c, changed);
    if (c->publishing) return;
    struct x11_selection *entry = c->entry;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    entry->time = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (!entry->client) return;
    clip_cancel_x(c);
    struct x11_client *owner = entry->client;
    uint8_t *out = queue_event(owner, SelectionClear);
    if (out) {
        put32(owner, out + 4, entry->time);
        put32(owner, out + 8, entry->owner->id);
        put32(owner, out + 12, entry->atom);
    }
    entry->owner = NULL;
    entry->client = NULL;
}

static bool clip_init(struct x12_x11 *s)
{
    s->clips = calloc(1, sizeof(*s->clips));
    if (!s->clips) return false;
    for (unsigned i = 0; i < CLIP_CHANNELS; i++) {
        struct clipboard *c = &s->clips->channels[i];
        c->server = s;
        c->entry = &s->selections[i];
        c->entry->atom = i == CLIP_PRIMARY ? XA_PRIMARY :
            server_atom(s, i == CLIP_DRAG ? "XdndSelection" : "CLIPBOARD");
        c->targets = server_atom(s, "TARGETS");
        c->timestamp = server_atom(s, "TIMESTAMP");
        c->utf8 = server_atom(s, "UTF8_STRING");
        c->incr = server_atom(s, "INCR");
        if (i == CLIP_DRAG) continue;
        c->selection = i == CLIP_PRIMARY ? &s->compositor->primary : &s->compositor->clipboard;
        c->changed.notify = clip_seat_changed;
        wl_signal_add(&c->selection->changed, &c->changed);
    }
    return true;
}

static void clip_disconnect(struct x12_x11 *s, struct x11_client *client, uint32_t window)
{
    if (!s->clips) return;
    struct xdnd *d = &s->clips->xdnd;
    if (d->drag && ((!client && !window) || d->source->id == window || d->target->id == window ||
                    d->source->owner == client || d->target->owner == client))
        x12_drag_complete(d->drag, false);
    for (unsigned i = 0; i < CLIP_SLOTS; i++) {
        struct conversion *t = &s->clips->slots[i];
        if (t->clip && ((!client && !window) || (client && t->client == client) ||
                        (window && t->window == window))) clip_finish(t);
    }
}

static void clip_destroy(struct x12_x11 *s)
{
    if (!s->clips) return;
    clip_disconnect(s, NULL, 0);
    for (unsigned i = 0; i < CLIP_DRAG; i++) {
        struct clipboard *c = &s->clips->channels[i];
        wl_list_remove(&c->changed.link);
        if (c->entry->owner && clip_types(c)) clip_publish(c, NULL);
    }
    free(s->clips);
    s->clips = NULL;
}
