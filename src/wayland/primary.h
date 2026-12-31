#ifndef X12_PRIMARY_H
#define X12_PRIMARY_H

#include <stdbool.h>
#include <wayland-server-core.h>

struct x12_server;

struct x12_primary_source {
    struct wl_array mime_types;
    /* send takes ownership of the descriptor. */
    void (*send)(struct x12_primary_source *, const char *, int);
    void (*destroy)(struct x12_primary_source *);
};

struct x12_primary {
    struct x12_primary_source *source;
    struct wl_list devices;
    struct wl_signal changed;
    struct wl_listener focus;
    uint32_t serial;
};

bool x12_primary_init(struct x12_server *server);
void x12_primary_set(struct x12_primary *primary, struct x12_primary_source *source,
                     uint32_t serial);

#endif
