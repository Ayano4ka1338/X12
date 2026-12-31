#ifndef X12_PARENT_H
#define X12_PARENT_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <pixman.h>

struct x12_server;
struct x12_pixels;
struct wl_event_loop;
struct wl_event_source;
struct xkb_keymap;
struct wlr_output_state;

/* Client-side window transports. No compositor objects cross the wire. */
struct x12_parent {
    struct x12_server *server;
    struct wl_event_source *source;
    void *transport;
    struct x12_pixels *(*acquire)(struct x12_parent *, int, int,
                                  const pixman_region32_t *, pixman_region32_t *);
    bool (*present)(struct x12_parent *, const uint32_t *, size_t, int, int,
                    const pixman_region32_t *);
    void (*close)(struct x12_parent *);
    int width, height;
    struct x12_presentation *timing;
    uint32_t sequence;
    bool wayland, local_keymap, waiting, request_timing, host_timing;
};

struct x12_pixels *x12_parent_page(int width, int height, int *fd, uint32_t **data);
void x12_parent_drop(struct x12_pixels *pixels);
bool x12_parent_available(struct x12_pixels *pixels);
bool x12_parent_start(struct x12_server *server, bool wayland);
void x12_parent_stop(struct x12_server *server);
bool x12_parent_open_x11(struct x12_parent *parent, struct wl_event_loop *loop);
bool x12_parent_open_wayland(struct x12_parent *parent, struct wl_event_loop *loop);
bool x12_parent_submit(struct x12_parent *parent, const struct wlr_output_state *state);
void x12_parent_frame(struct x12_parent *parent, bool presented);
void x12_parent_resize(struct x12_parent *parent, int width, int height);
void x12_parent_repaint(struct x12_parent *parent);
void x12_parent_quit(struct x12_parent *parent);
void x12_parent_motion(struct x12_parent *parent, uint32_t time, double x, double y);
void x12_parent_button(struct x12_parent *parent, uint32_t time, uint32_t button, bool pressed);
void x12_parent_scroll(struct x12_parent *parent, uint32_t time, unsigned axis,
                       double delta, int discrete, unsigned source);
void x12_parent_key(struct x12_parent *parent, uint32_t time, uint32_t key, bool pressed);
void x12_parent_repeat(struct x12_parent *parent, int32_t rate, int32_t delay);
void x12_parent_modifiers(struct x12_parent *parent, uint32_t depressed, uint32_t latched,
                          uint32_t locked, uint32_t group);
void x12_parent_keymap(struct x12_parent *parent, struct xkb_keymap *keymap);
void x12_parent_release(struct x12_parent *parent, bool keyboard);

#endif
