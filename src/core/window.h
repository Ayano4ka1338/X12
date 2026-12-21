#ifndef X12_WINDOW_H
#define X12_WINDOW_H

#include "../server/server.h"

struct x12_window {
    struct x12_server *server;
    struct wlr_surface *surface;
    struct wlr_scene_tree *tree;
    void (*activate)(struct x12_window *window, bool active);
};

bool x12_window_init(struct x12_window *window, struct x12_server *server,
                     struct wlr_surface *surface);
void x12_window_focus(struct x12_window *window);
void x12_window_hide(struct x12_window *window);

#endif
