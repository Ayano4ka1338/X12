#define _GNU_SOURCE
#include "server.h"

#include <X11/X.h>
#include <X11/Xatom.h>
#include <X11/Xproto.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-server-core.h>

enum {
    X11_ROOT = 0x100,
    X11_COLORMAP = 0x101,
    X11_VISUAL = 0x102,
    X11_WIDTH = 1024,
    X11_HEIGHT = 768,
    X11_MAX_REQUEST = 65535 * 4,
    X11_MAX_CLIENTS = 16,
    X11_MAX_GCS = 32,
    X11_ID_MASK = 0x000fffff,
};

struct x12_x11 {
    struct wl_event_loop *loop;
    struct wl_event_source *listener, *abstract_listener;
    struct wl_list clients;
    unsigned client_count;
    uint32_t slots;
    int fd, abstract_fd, display;
    struct sockaddr_un address;
};

struct x11_gc {
    uint32_t id, foreground, background;
};

struct x11_client {
    struct x12_x11 *server;
    struct wl_event_source *source;
    struct wl_list link;
    int fd;
    unsigned slot;
    bool established, big_endian, closing;
    uint16_t sequence;
    struct x11_gc graphics_contexts[X11_MAX_GCS];
    size_t input_size, output_size, output_sent;
    uint8_t input[X11_MAX_REQUEST];
    uint8_t output[128];
};

static uint16_t get16(const struct x11_client *client, const uint8_t *p)
{
    if (client->big_endian)
        return (uint16_t)p[0] << 8 | p[1];
    return (uint16_t)p[1] << 8 | p[0];
}

static void put16(const struct x11_client *client, uint8_t *p, uint16_t value)
{
    p[client->big_endian ? 1 : 0] = value;
    p[client->big_endian ? 0 : 1] = value >> 8;
}

static uint32_t get32(const struct x11_client *client, const uint8_t *p)
{
    uint32_t first = get16(client, p);
    uint32_t second = get16(client, p + 2);
    return client->big_endian ? first << 16 | second : second << 16 | first;
}

static void put32(const struct x11_client *client, uint8_t *p, uint32_t value)
{
    put16(client, p, client->big_endian ? value >> 16 : value);
    put16(client, p + 2, client->big_endian ? value : value >> 16);
}

static size_t padded(size_t size)
{
    return (size + 3) & ~(size_t)3;
}

static void client_destroy(struct x11_client *client)
{
    client->server->slots &= ~(UINT32_C(1) << client->slot);
    client->server->client_count--;
    wl_list_remove(&client->link);
    wl_event_source_remove(client->source);
    close(client->fd);
    free(client);
}

static void setup_reply(struct x11_client *client)
{
    /* Success prefix, server descriptor, vendor, format, screen, depth, visual. */
    uint8_t *out = client->output;
    client->output_size = 124;
    memset(out, 0, client->output_size);
    out[0] = 1;
    put16(client, out + 2, 11);
    put16(client, out + 6, (client->output_size - 8) / 4);

    uint8_t *setup = out + 8;
    put32(client, setup, 1);
    put32(client, setup + 4, (client->slot + 1) << 20);
    put32(client, setup + 8, X11_ID_MASK);
    put16(client, setup + 16, 3);
    put16(client, setup + 18, X11_MAX_REQUEST / 4);
    setup[20] = 1;
    setup[21] = 1;
    setup[24] = 32;
    setup[25] = 32;
    setup[26] = 8;
    setup[27] = 255;
    memcpy(setup + 32, "X12", 3);

    uint8_t *format = setup + 36;
    format[0] = 24;
    format[1] = 32;
    format[2] = 32;

    uint8_t *screen = format + 8;
    put32(client, screen, X11_ROOT);
    put32(client, screen + 4, X11_COLORMAP);
    put32(client, screen + 8, 0xffffff);
    put16(client, screen + 20, X11_WIDTH);
    put16(client, screen + 22, X11_HEIGHT);
    put16(client, screen + 24, 271);
    put16(client, screen + 26, 203);
    put16(client, screen + 28, 1);
    put16(client, screen + 30, 1);
    put32(client, screen + 32, X11_VISUAL);
    screen[38] = 24;
    screen[39] = 1;

    uint8_t *depth = screen + 40;
    depth[0] = 24;
    put16(client, depth + 2, 1);
    uint8_t *visual = depth + 8;
    put32(client, visual, X11_VISUAL);
    visual[4] = TrueColor;
    visual[5] = 8;
    put16(client, visual + 6, 256);
    put32(client, visual + 8, 0xff0000);
    put32(client, visual + 12, 0x00ff00);
    put32(client, visual + 16, 0x0000ff);
}

static void setup_failure(struct x11_client *client)
{
    static const char reason[] = "X12 requires X11 version 11.0";
    uint8_t *out = client->output;
    client->output_size = 8 + padded(sizeof(reason) - 1);
    memset(out, 0, client->output_size);
    out[1] = sizeof(reason) - 1;
    put16(client, out + 2, 11);
    put16(client, out + 6, (client->output_size - 8) / 4);
    memcpy(out + 8, reason, sizeof(reason) - 1);
    client->closing = true;
}

static uint8_t *packet(struct x11_client *client, uint8_t type)
{
    uint8_t *out = client->output;
    client->output_size = 32;
    memset(out, 0, client->output_size);
    out[0] = type;
    put16(client, out + 2, client->sequence);
    return out;
}

static void request_error(struct x11_client *client, uint8_t opcode,
                          uint8_t error, uint32_t value)
{
    uint8_t *out = packet(client, 0);
    out[1] = error;
    put32(client, out + 4, value);
    out[10] = opcode;
}

static void create_gc(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint32_t id = get32(client, in + 4);
    uint32_t drawable = get32(client, in + 8);
    uint32_t mask = get32(client, in + 12);
    if (mask & ~((UINT32_C(1) << (GCLastBit + 1)) - 1)) {
        request_error(client, X_CreateGC, BadValue, mask);
        return;
    }
    unsigned values = 0;
    for (uint32_t bits = mask; bits; bits &= bits - 1)
        values++;
    if (size != 16 + 4 * values) {
        request_error(client, X_CreateGC, BadLength, 0);
        return;
    }
    if (drawable != X11_ROOT) {
        request_error(client, X_CreateGC, BadDrawable, drawable);
        return;
    }
    if ((id & ~(uint32_t)X11_ID_MASK) != (client->slot + 1) << 20) {
        request_error(client, X_CreateGC, BadIDChoice, id);
        return;
    }

    struct x11_gc *empty = NULL;
    for (size_t i = 0; i < X11_MAX_GCS; ++i) {
        struct x11_gc *gc = &client->graphics_contexts[i];
        if (gc->id == id) {
            request_error(client, X_CreateGC, BadIDChoice, id);
            return;
        }
        if (!gc->id && !empty)
            empty = gc;
    }
    if (!empty) {
        request_error(client, X_CreateGC, BadAlloc, 0);
        return;
    }
    if (mask & ~(GCForeground | GCBackground)) {
        request_error(client, X_CreateGC, BadImplementation, 0);
        return;
    }
    *empty = (struct x11_gc){.id = id, .background = 1};
    const uint8_t *value = in + 16;
    if (mask & GCForeground) {
        empty->foreground = get32(client, value);
        value += 4;
    }
    if (mask & GCBackground)
        empty->background = get32(client, value);
}

static void free_gc(struct x11_client *client, uint32_t id)
{
    for (size_t i = 0; id && i < X11_MAX_GCS; ++i) {
        if (client->graphics_contexts[i].id == id) {
            client->graphics_contexts[i].id = 0;
            return;
        }
    }
    request_error(client, X_FreeGC, BadGC, id);
}

static void request(struct x11_client *client, size_t size)
{
    const uint8_t *in = client->input;
    uint8_t opcode = in[0];
    client->sequence++;

    switch (opcode) {
    case X_NoOperation:
        return;
    case X_GetInputFocus:
    case X_ListExtensions:
        if (size == 4) {
            packet(client, 1);
            return;
        }
        break;
    case X_QueryExtension:
        if (size >= 8 && size == 8 + padded(get16(client, in + 4))) {
            packet(client, 1);
            return;
        }
        break;
    case X_QueryBestSize:
        if (size == 12) {
            uint32_t drawable = get32(client, in + 4);
            uint16_t width = get16(client, in + 8);
            uint16_t height = get16(client, in + 10);
            if (in[1] > StippleShape)
                request_error(client, opcode, BadValue, in[1]);
            else if (drawable != X11_ROOT)
                request_error(client, opcode, BadDrawable, drawable);
            else {
                if (in[1] == CursorShape) {
                    if (width > 64)
                        width = 64;
                    if (height > 64)
                        height = 64;
                }
                uint8_t *out = packet(client, 1);
                put16(client, out + 8, width);
                put16(client, out + 10, height);
            }
            return;
        }
        break;
    case X_CreateGC:
        if (size >= 16) {
            create_gc(client, size);
            return;
        }
        break;
    case X_FreeGC:
        if (size == 8) {
            free_gc(client, get32(client, in + 4));
            return;
        }
        break;
    case X_GetProperty:
        if (size == 24) {
            uint32_t window = get32(client, in + 4);
            uint32_t property = get32(client, in + 8);
            uint32_t type = get32(client, in + 12);
            if (in[1] > 1)
                request_error(client, opcode, BadValue, in[1]);
            else if (window != X11_ROOT)
                request_error(client, opcode, BadWindow, window);
            else if (property == None || property > XA_LAST_PREDEFINED)
                request_error(client, opcode, BadAtom, property);
            else if (type > XA_LAST_PREDEFINED)
                request_error(client, opcode, BadAtom, type);
            else
                packet(client, 1);
            return;
        }
        break;
    case X_GetGeometry:
    case X_QueryTree:
    case X_GetWindowAttributes:
    case X_ListProperties:
        if (size == 8) {
            uint32_t id = get32(client, in + 4);
            if (id != X11_ROOT) {
                request_error(client, opcode,
                              opcode == X_GetGeometry ? BadDrawable : BadWindow, id);
                return;
            }
            uint8_t *out = packet(client, 1);
            if (opcode == X_GetWindowAttributes) {
                client->output_size = 44;
                memset(out + 32, 0, 12);
                put32(client, out + 4, 3);
                put32(client, out + 8, X11_VISUAL);
                put16(client, out + 12, InputOutput);
                put32(client, out + 16, UINT32_MAX);
                out[25] = 1;
                out[26] = IsViewable;
                put32(client, out + 28, X11_COLORMAP);
            } else if (opcode == X_GetGeometry) {
                put32(client, out + 8, X11_ROOT);
                out[1] = 24;
                put16(client, out + 16, X11_WIDTH);
                put16(client, out + 18, X11_HEIGHT);
            } else if (opcode == X_QueryTree) {
                put32(client, out + 8, X11_ROOT);
            }
            return;
        }
        break;
    default:
        request_error(client, opcode, BadRequest, 0);
        return;
    }
    request_error(client, opcode, BadLength, 0);
}

/* Read one message at a time so pipelining cannot grow the reply queue. */
static int read_until(struct x11_client *client, size_t size)
{
    while (client->input_size < size) {
        ssize_t count = recv(client->fd, client->input + client->input_size,
                             size - client->input_size, 0);
        if (count > 0) {
            client->input_size += (size_t)count;
        } else if (count == 0) {
            return -1;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        } else if (errno != EINTR) {
            return -1;
        }
    }
    return 1;
}

static int read_message(struct x11_client *client)
{
    const uint8_t *in = client->input;
    int result = read_until(client, client->established ? 4 : 12);
    if (result <= 0)
        return result;

    size_t size;
    if (client->established) {
        size = (size_t)get16(client, in + 2) * 4;
        if (size == 0) {
            client->sequence++;
            request_error(client, in[0], BadLength, 0);
            client->closing = true;
            return 1;
        }
    } else {
        if (in[0] != 'B' && in[0] != 'l')
            return -1;
        client->big_endian = in[0] == 'B';
        size = 12 + padded(get16(client, in + 6)) + padded(get16(client, in + 8));
    }
    result = read_until(client, size);
    if (result <= 0)
        return result;

    if (client->established) {
        request(client, size);
    } else if (get16(client, in + 2) == 11 && get16(client, in + 4) == 0) {
        client->established = true;
        setup_reply(client);
    } else {
        setup_failure(client);
    }
    client->input_size = 0;
    return 1;
}

static int client_ready(int fd, uint32_t mask, void *data)
{
    struct x11_client *client = data;
    if (mask & WL_EVENT_ERROR)
        goto disconnect;

    for (unsigned processed = 0; processed < 32; ++processed) {
        while (client->output_sent < client->output_size) {
            ssize_t count = send(fd, client->output + client->output_sent,
                                 client->output_size - client->output_sent,
                                 MSG_NOSIGNAL);
            if (count > 0) {
                client->output_sent += (size_t)count;
            } else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                wl_event_source_fd_update(client->source, WL_EVENT_WRITABLE);
                return 0;
            } else if (count == 0 || errno != EINTR) {
                goto disconnect;
            }
        }
        client->output_sent = client->output_size = 0;
        if (client->closing)
            goto disconnect;
        int result = read_message(client);
        if (result < 0 || (result == 0 && (mask & WL_EVENT_HANGUP)))
            goto disconnect;
        if (result == 0)
            break;
    }
    wl_event_source_fd_update(client->source,
        client->output_size ? WL_EVENT_WRITABLE : WL_EVENT_READABLE);
    return 0;

disconnect:
    client_destroy(client);
    return 0;
}

static int listener_ready(int fd, uint32_t mask, void *data)
{
    struct x12_x11 *server = data;
    if (!(mask & WL_EVENT_READABLE))
        return 0;
    for (unsigned accepted = 0; accepted < X11_MAX_CLIENTS; ++accepted) {
        int client_fd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (client_fd < 0)
            break;

        struct ucred peer;
        socklen_t length = sizeof(peer);
        if (server->client_count == X11_MAX_CLIENTS ||
            getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) < 0 ||
            peer.uid != geteuid()) {
            close(client_fd);
            continue;
        }

        struct x11_client *client = calloc(1, sizeof(*client));
        if (!client) {
            close(client_fd);
            continue;
        }
        client->server = server;
        client->fd = client_fd;
        while (server->slots & (UINT32_C(1) << client->slot))
            client->slot++;
        client->source = wl_event_loop_add_fd(server->loop, client_fd,
                                              WL_EVENT_READABLE, client_ready, client);
        if (!client->source) {
            close(client_fd);
            free(client);
            continue;
        }
        server->slots |= UINT32_C(1) << client->slot;
        server->client_count++;
        wl_list_insert(&server->clients, &client->link);
    }
    return 0;
}

struct x12_x11 *x12_x11_create(struct wl_event_loop *loop)
{
    struct x12_x11 *server = calloc(1, sizeof(*server));
    if (!server)
        return NULL;
    server->loop = loop;
    server->fd = server->abstract_fd = -1;
    server->display = -1;
    wl_list_init(&server->clients);
    server->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (server->fd < 0)
        goto fail;

    server->address.sun_family = AF_UNIX;
    for (int display = 90; display < 200; ++display) {
        snprintf(server->address.sun_path, sizeof(server->address.sun_path),
                 "/tmp/.X11-unix/X%d", display);

        struct sockaddr_un abstract = {.sun_family = AF_UNIX};
        size_t length = strlen(server->address.sun_path);
        memcpy(abstract.sun_path + 1, server->address.sun_path, length);
        server->abstract_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (server->abstract_fd < 0)
            goto fail;
        if (bind(server->abstract_fd, (struct sockaddr *)&abstract,
                 offsetof(struct sockaddr_un, sun_path) + length + 1) < 0) {
            if (errno != EADDRINUSE)
                goto fail;
        } else if (bind(server->fd, (struct sockaddr *)&server->address,
                        sizeof(server->address)) == 0) {
            server->display = display;
            break;
        } else if (errno != EADDRINUSE) {
            goto fail;
        }
        close(server->abstract_fd);
        server->abstract_fd = -1;
    }
    if (server->display < 0 ||
        chmod(server->address.sun_path, S_IRUSR | S_IWUSR) < 0 ||
        listen(server->fd, X11_MAX_CLIENTS) < 0 ||
        listen(server->abstract_fd, X11_MAX_CLIENTS) < 0)
        goto fail;
    server->listener = wl_event_loop_add_fd(loop, server->fd, WL_EVENT_READABLE,
                                            listener_ready, server);
    server->abstract_listener = wl_event_loop_add_fd(loop, server->abstract_fd,
        WL_EVENT_READABLE, listener_ready, server);
    if (!server->listener || !server->abstract_listener)
        goto fail;
    return server;

fail:
    x12_x11_destroy(server);
    return NULL;
}

int x12_x11_display_number(const struct x12_x11 *server)
{
    return server->display;
}

void x12_x11_destroy(struct x12_x11 *server)
{
    if (!server)
        return;
    struct x11_client *client, *next;
    wl_list_for_each_safe(client, next, &server->clients, link)
        client_destroy(client);
    if (server->listener)
        wl_event_source_remove(server->listener);
    if (server->abstract_listener)
        wl_event_source_remove(server->abstract_listener);
    if (server->abstract_fd >= 0)
        close(server->abstract_fd);
    if (server->fd >= 0)
        close(server->fd);
    if (server->display >= 0)
        unlink(server->address.sun_path);
    free(server);
}
