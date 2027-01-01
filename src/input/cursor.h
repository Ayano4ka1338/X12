#ifndef X12_CURSOR_H
#define X12_CURSOR_H

#include <stdbool.h>
#include <wayland-server-core.h>

struct x12_server;
struct wlr_pointer;
struct wlr_surface;
struct wlr_output;

struct x12_sprite {
    struct wlr_scene_output *scene;
    struct x12_server *server;
    struct wlr_output_cursor *backend;
    struct wlr_output *entered;
    struct wl_listener output_bind;
    struct x12_pixels *image;
    int x, y;
    bool visible;
};

struct x12_cursor {
    double x, y;
    struct wl_listener layout, commit, destroy;
    struct wl_event_source *animation;
    struct x12_pixels *image;
    struct x12_theme *theme;
    const struct x12_shape *shape;
    unsigned frame;
    double hotspot_x, hotspot_y;
};

const char *x12_resize_cursor(unsigned edges);
void x12_cursor_init(struct x12_server *server);
void x12_cursor_finish(struct x12_server *server);
void x12_cursor_move_focused(struct x12_server *server, double dx, double dy);
void x12_cursor_warp(struct x12_server *server, double x, double y);
bool x12_cursor_absolute(struct x12_server *server, struct wlr_pointer *pointer,
                         double nx, double ny, double *x, double *y);
void x12_cursor_set_name(struct x12_server *server, const char *name);
void x12_cursor_set_surface(struct x12_server *server, struct wlr_surface *surface,
                            int hotspot_x, int hotspot_y);
struct x12_sprite *x12_output_sprite(struct wlr_output *output);
void x12_sprite_finish(struct x12_sprite *sprite);
bool x12_sprite_renderer(struct x12_sprite *sprite, bool native);

#endif
