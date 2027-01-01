/* Local DRI3 transport for linear, single-plane XRGB drawables. The
 * render node is opened afresh for each Open, never the display master. */
static void find_render_node(struct x12_x11 *server)
{
    const char *vendor = getenv("__GLX_VENDOR_LIBRARY_NAME");
    if (!vendor || strcmp(vendor, "nvidia") || le32toh(1) != 1) return;
    drmDevicePtr devices[16];
    int count = drmGetDevices2(0, devices, 16);
    if (count < 0) return;
    for (int i = 0; i < count; ++i) {
        drmDevicePtr dev = devices[i];
        if (!(dev->available_nodes & (1 << DRM_NODE_RENDER)) ||
            dev->bustype != DRM_BUS_PCI || dev->deviceinfo.pci->vendor_id != 0x10de)
            continue;
        const char *path = dev->nodes[DRM_NODE_RENDER];
        if (strlen(path) >= sizeof(server->render_node) || access(path, R_OK | W_OK))
            continue;
        strcpy(server->render_node, path);
        break;
    }
    drmFreeDevices(devices, count);
}

/* Never read past a request boundary. A descriptor can arrive with any
 * fragment, and remains owned by that request until a successful import. */
static ssize_t receive_with_fd(struct x11_client *client, void *dst, size_t bytes)
{
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } control;
    struct iovec vec = {dst, bytes};
    struct msghdr msg = {
        .msg_iov = &vec, .msg_iovlen = 1,
        .msg_control = control.data, .msg_controllen = sizeof(control.data),
    };
    ssize_t n = recvmsg(client->fd, &msg, MSG_CMSG_CLOEXEC);
    if (n <= 0) return n;
    bool invalid = msg.msg_flags & MSG_CTRUNC;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < count; ++i) {
            int fd;
            memcpy(&fd, CMSG_DATA(c) + i * sizeof(fd), sizeof(fd));
            if (client->received_fd < 0) client->received_fd = fd;
            else {
                close(fd);
                invalid = true;
            }
        }
    }
    if (!invalid) return n;
    errno = EPROTO;
    return -1;
}

static ssize_t send_with_fd(struct x11_client *client)
{
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct iovec vec = {client->output, client->output_size};
    struct msghdr msg = {
        .msg_iov = &vec, .msg_iovlen = 1,
        .msg_control = control.data, .msg_controllen = sizeof(control.data),
    };
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &client->reply_fd, sizeof(int));
    ssize_t n = sendmsg(client->fd, &msg, MSG_NOSIGNAL);
    /* Even a short successful write transfers the descriptor. */
    if (n > 0) {
        close(client->reply_fd);
        client->reply_fd = -1;
    }
    return n;
}

static bool dma_read_sync(int fd, uint64_t phase)
{
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_READ | phase};
    int result;
    do result = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    while (result < 0 && errno == EINTR);
    return result == 0;
}

static void dri3_request(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    struct x12_x11 *server = client->server;
    uint32_t value = 0;
    uint8_t error = BadLength;
    switch (in[1]) {
    case X_DRI3QueryVersion: {
        if (size != 12) break;
        uint8_t *out = packet(client, 1);
        put32(client, out + 8, 1);
        put32(client, out + 12, 2);
        return;
    }
    case X_DRI3Open: {
        if (size != 12) break;
        value = get32(client, in + 4);
        if (value != X11_ROOT && !find_window(server, value) && !find_pixmap(server, value)) {
            error = BadDrawable;
            break;
        }
        if (get32(client, in + 8)) { error = BadMatch; break; }
        client->reply_fd = open(server->render_node, O_RDWR | O_CLOEXEC);
        if (client->reply_fd < 0) { error = BadAccess; break; }
        packet(client, 1)[1] = 1;
        return;
    }
    case xDRI3GetSupportedModifiers: {
        if (size != 12) break;
        value = get32(client, in + 4);
        if (value != X11_ROOT && !find_window(server, value)) { error = BadWindow; break; }
        uint8_t *out = packet(client, 1);
        if (in[8] == 24 && in[9] == 32) {
            put32(client, out + 4, 4);
            put32(client, out + 8, 1);
            put32(client, out + 12, 1);
            memset(out + 32, 0, 16); /* DRM_FORMAT_MOD_LINEAR for window and screen */
            client->output_size += 16;
        }
        return;
    }
    case xDRI3PixmapFromBuffers: {
        if (size != 64) break;
        value = get32(client, in + 8);
        if (value != X11_ROOT && !find_window(server, value)) { error = BadWindow; break; }
        value = get32(client, in + 4);
        if (!resource_id_available(client, value)) { error = BadIDChoice; break; }
        uint16_t w = get16(client, in + 16), h = get16(client, in + 18);
        int fd = client->received_fd;
        error = BadMatch;
        if (!w || !h || fd < 0 || in[12] != 1 || in[52] != 24 || in[53] != 32 ||
            get32(client, in + 20) != 4u * w || get32(client, in + 24) ||
            get32(client, in + 56) || get32(client, in + 60)) break;
        off_t length = lseek(fd, 0, SEEK_END);
        if (length < (int64_t)w * h * 4 || !dma_read_sync(fd, DMA_BUF_SYNC_START) ||
            !dma_read_sync(fd, DMA_BUF_SYNC_END)) break;
        if (!allocate_pixmap(client, value, w, h, 24, fd)) { error = BadAlloc; break; }
        client->received_fd = -1;
        return;
    }
    default:
        error = BadRequest;
    }
    request_error(client, X11_DRI3, error, value);
    put16(client, client->output + 8, in[1]);
}

static void present_u64(struct x11_client *client, uint8_t *out, uint64_t value)
{
    put32(client, out, client->big_endian ? value >> 32 : value);
    put32(client, out + 4, client->big_endian ? value : value >> 32);
}

static void present_copied(struct x12_x11 *server, uint32_t window, uint32_t pixmap,
                           uint32_t serial)
{
    uint64_t ust = monotonic_ns() / 1000;
    uint64_t msc = present_msc(server, ust);
    struct x11_client *client;
    wl_list_for_each(client, &server->clients, link) {
        for (size_t i = 0; i < sizeof(client->present) / sizeof(client->present[0]); ++i) {
            const struct present_subscription *sub = &client->present[i];
            if (!sub->id || sub->window != window) continue;
            for (int type = PresentCompleteNotify; type <= PresentIdleNotify; ++type) {
                if (!(sub->mask & (1u << type))) continue;
                bool complete = type == PresentCompleteNotify;
                uint8_t *out = queue_sized_event(client, GenericEvent, complete ? 40 : 32);
                if (!out) continue;
                out[1] = X11_PRESENT;
                put32(client, out + 4, complete ? 2 : 0);
                put16(client, out + 8, type);
                put32(client, out + 12, sub->id);
                put32(client, out + 16, window);
                put32(client, out + 20, serial);
                if (complete) {
                    out[10] = PresentCompleteKindPixmap;
                    out[11] = PresentCompleteModeCopy;
                    present_u64(client, out + 24, ust);
                    present_u64(client, out + 32, msc);
                } else {
                    put32(client, out + 24, pixmap);
                }
            }
        }
    }
}

static void cancel_presentation(struct x11_client *client)
{
    if (!client->presentation.source) return;
    wl_event_source_remove(client->presentation.source);
    client->presentation.source = NULL;
    client->presentation.window = 0;
    pixmap_unref(client->presentation.pixmap);
    client->presentation.pixmap = NULL;
    if (!client->closing) update_client_interest(client);
}

/* Copy into a reusable server-owned page before returning the GPU buffer.
 * No client mapping survives in a scene node or the presentation worker. */
static bool copy_presented(struct x11_window *window, struct x11_pixmap *pm)
{
    int fd = pm->dma_fd;
    if (fd >= 0 && !dma_read_sync(fd, DMA_BUF_SYNC_START)) return false;
    struct wlr_box area = {0, 0, pm->width, pm->height};
    if (area.width > window->width) area.width = window->width;
    if (area.height > window->height) area.height = window->height;
    bool full = area.width == window->width && area.height == window->height;
    struct x12_pixels *dst = NULL;
    if (full && window->pixels && !window->upload_rows &&
        !(window->pixels_pending && x12_pixels_writable(window->pixels)))
        dst = acquire_image_page(window);
    bool replacement = dst != NULL;
    if (!dst) dst = writable_window(window, !full);
    if (dst) {
        if (area.width == window->width && area.width == pm->width)
            memcpy(dst->data, pm->pixels->data, (size_t)area.width * area.height * 4);
        else
            for (int y = 0; y < area.height; ++y)
                memcpy(dst->data + (size_t)y * window->width,
                       pm->pixels->data + (size_t)y * pm->width, (size_t)area.width * 4);
    }
    if (fd >= 0) dma_read_sync(fd, DMA_BUF_SYNC_END);
    if (!dst) return false;
    if (replacement) {
        publish_image_page(window, dst);
        return true;
    }
    if (publish_region(window, dst, area)) return true;
    if (dst != window->pixels) x12_pixels_unref(dst);
    return false;
}

static int resume_presentation(void *data);

static int dma_ready(int fd, uint32_t mask, void *data)
{
    (void)fd;
    (void)mask;
    return resume_presentation(data);
}

/* A queued present holds only its sending connection. Input and other
 * clients remain dispatchable while the producer or display clock runs. */
static int resume_presentation(void *data)
{
    struct x11_client *client = data;
    struct x12_x11 *server = client->server;
    struct x11_pixmap *pm = client->presentation.pixmap;
    if (client->presentation.source) {
        wl_event_source_remove(client->presentation.source);
        client->presentation.source = NULL;
    }
    uint64_t ust = monotonic_ns() / 1000;
    uint64_t msc = present_msc(server, ust);
    uint64_t target = client->presentation.target;
    uint8_t error = BadAlloc;
    if (target > msc && server->refresh) {
        uint64_t ticks = target - msc;
        if (ticks > server->refresh) ticks = server->refresh;
        uint64_t phase = ((ust - server->msc_epoch) % 1000000000) * server->refresh % 1000000000;
        uint64_t delay = (ticks * 1000000000 - phase + server->refresh - 1) / server->refresh;
        struct wl_event_source *timer = wl_event_loop_add_timer(server->loop, resume_presentation, client);
        if (!timer) goto done;
        if (wl_event_source_timer_update(timer, (delay + 999) / 1000) < 0) {
            wl_event_source_remove(timer);
            goto done;
        }
        client->presentation.source = timer;
        return 0;
    }
    if (pm->dma_fd >= 0) {
        struct pollfd read = {.fd = pm->dma_fd, .events = POLLIN};
        int ready;
        do ready = poll(&read, 1, 0); while (ready < 0 && errno == EINTR);
        if (!ready) {
            client->presentation.source = wl_event_loop_add_fd(server->loop, pm->dma_fd,
                WL_EVENT_READABLE, dma_ready, client);
            if (client->presentation.source) return 0;
            goto done;
        }
        if (ready < 0 || !(read.revents & POLLIN)) goto done;
    }
    struct x11_window *window = find_window(server, client->presentation.window);
    if (!window) { error = BadWindow; goto done; }
    if (!copy_presented(window, pm)) goto done;
    present_copied(server, window->id, pm->id, client->presentation.serial);
    error = 0;
done:
    if (error) {
        uint8_t *out = queue_sized_event(client, 0, 32);
        if (out) {
            out[1] = error;
            put32(client, out + 4, pm->id);
            put16(client, out + 8, X_PresentPixmap);
            out[10] = X11_PRESENT;
        }
    }
    client->presentation.window = 0;
    client->presentation.pixmap = NULL;
    pixmap_unref(pm);
    update_client_interest(client);
    return 0;
}

static uint64_t present_get64(struct x11_client *client, const uint8_t *in)
{
    uint64_t a = get32(client, in), b = get32(client, in + 4);
    return client->big_endian ? (a << 32) | b : (b << 32) | a;
}

static void present_pixmap(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t value = 0;
    uint8_t error = BadLength;
    if (size != 72) goto fail;
    value = get32(client, in + 4);
    struct x11_window *window = find_window(client->server, value);
    if (!window || window->input_only) { error = BadWindow; goto fail; }
    value = get32(client, in + 8);
    struct x11_pixmap *pm = find_pixmap(client->server, value);
    if (!pm) { error = BadPixmap; goto fail; }
    error = BadMatch;
    uint32_t options = get32(client, in + 40);
    if (pm->depth != 24 || get32(client, in + 16) || get32(client, in + 20) ||
        get32(client, in + 24) || get32(client, in + 32) || get32(client, in + 36) ||
        (options & ~(PresentOptionCopy | PresentOptionAsync | PresentOptionSuboptimal))) goto fail;
    uint64_t target = present_get64(client, in + 48);
    uint64_t divisor = present_get64(client, in + 56);
    uint64_t remainder = present_get64(client, in + 64);
    if (remainder && remainder >= divisor) { error = BadValue; goto fail; }
    uint64_t current = present_msc(client->server, monotonic_ns() / 1000);
    if (target <= current) {
        target = current + !(options & PresentOptionAsync);
        if (divisor) {
            uint64_t mod = target % divisor;
            uint64_t delta = remainder >= mod ? remainder - mod : divisor - (mod - remainder);
            if (delta > UINT64_MAX - target) { error = BadValue; goto fail; }
            target += delta;
        }
    }
    client->presentation.target = target;
    client->presentation.serial = get32(client, in + 12);
    client->presentation.window = window->id;
    client->presentation.pixmap = pm;
    pm->references++;
    resume_presentation(client);
    return;
fail:
    request_error(client, X11_PRESENT, error, value);
    put16(client, client->output + 8, X_PresentPixmap);
}
