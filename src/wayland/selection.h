#ifndef X12_SELECTION_H
#define X12_SELECTION_H

#include <stdbool.h>
#include <wayland-server-core.h>

struct x12_server;
struct wlr_surface;

struct x12_selection_source {
    struct wl_array mime_types;
    /* send takes ownership of the descriptor. */
    void (*send)(struct x12_selection_source *, const char *, int);
    void (*destroy)(struct x12_selection_source *);
};

struct x12_selection {
    struct x12_server *server;
    struct x12_selection_source *source;
    struct wl_list devices;
    struct wl_signal changed;
    struct wl_listener focus;
    uint32_t serial;
    bool primary;
};

bool x12_selection_init(struct x12_server *server);
void x12_selection_set(struct x12_selection *selection, struct x12_selection_source *source,
                       uint32_t serial);

void x12_drag_motion(struct x12_server *server, struct wlr_surface *surface,
                     double sx, double sy, uint32_t time);
void x12_drag_end(struct x12_server *server, bool drop);

#endif
