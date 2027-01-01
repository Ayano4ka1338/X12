#ifndef X12_LAYOUT_H
#define X12_LAYOUT_H

#include <wayland-server-core.h>
#include <wlr/util/box.h>

struct wlr_output;
struct wlr_scene_output;

struct x12_layout {
    struct wl_list outputs;
    struct wl_signal change;
    bool configuring;
};

struct x12_monitor {
    struct wl_list link, resources;
    struct x12_layout *layout;
    struct wlr_output *output;
    struct wlr_scene_output *scene;
    struct wl_listener commit, description;
    int x, y, width, height;
    bool automatic;
};

bool x12_layout_init(struct x12_layout *, struct wl_display *);
void x12_layout_attach(struct x12_layout *, struct x12_monitor *, struct wlr_scene_output *,
                       struct wl_display *);
void x12_layout_detach(struct x12_monitor *);
void x12_layout_update(struct x12_layout *);
struct x12_monitor *x12_layout_resource(struct x12_layout *, struct wl_resource *);
struct x12_monitor *x12_layout_get(struct x12_layout *, struct wlr_output *);
void x12_layout_box(struct x12_layout *, struct wlr_output *, struct wlr_box *);
struct wlr_output *x12_layout_at(struct x12_layout *, double x, double y);
struct wlr_output *x12_layout_center(struct x12_layout *);
struct wlr_output *x12_layout_project(struct x12_layout *, double *x, double *y);

#endif
