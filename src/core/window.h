#ifndef X12_WINDOW_H
#define X12_WINDOW_H

#include "../server/server.h"

enum x12_input_kind {
    X12_POINTER_MOTION,
    X12_POINTER_ENTER,
    X12_POINTER_LEAVE,
    X12_POINTER_BUTTON,
    X12_POINTER_SCROLL,
    X12_KEYBOARD_KEY,
};

struct x12_input_event {
    enum x12_input_kind kind;
    uint32_t time, code;
    uint16_t modifiers;
    bool pressed;
};

struct x12_window {
    struct x12_server *server;
    struct wlr_surface *surface;
    struct wlr_scene_tree *tree;
    void (*activate)(struct x12_window *window, bool active);
    void (*input)(struct x12_window *window, const struct x12_input_event *event);
    const char *cursor_name;
    bool focusable, explicit_pointer_grab;
};

bool x12_window_init(struct x12_window *window, struct x12_server *server,
                     struct wlr_surface *surface);
void x12_window_focus(struct x12_window *window);
void x12_window_set_focus(struct x12_server *server, struct x12_window *window);
void x12_window_hide(struct x12_window *window);

#endif
