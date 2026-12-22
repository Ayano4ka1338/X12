#include "window.h"
#include <wlr/types/wlr_seat.h>

bool x12_window_init(struct x12_window *window, struct x12_server *server,
                     struct wlr_surface *surface)
{
    window->server = server;
    window->surface = surface;
    window->focusable = true;
    window->tree = wlr_scene_tree_create(&server->scene->tree);
    if (!window->tree)
        return false;

    window->tree->node.data = window;
    int offset = 32 + 36 * (server->next_window++ % 8);
    wlr_scene_node_set_position(&window->tree->node, offset, offset);
    wlr_scene_node_set_enabled(&window->tree->node, false);
    return true;
}

void x12_window_focus(struct x12_window *window)
{
    wlr_scene_node_raise_to_top(&window->tree->node);
    x12_window_set_focus(window->server, window);
}

void x12_window_set_focus(struct x12_server *server, struct x12_window *window)
{
    struct x12_window *previous = server->focused;
    if (previous && previous != window && previous->activate)
        previous->activate(previous, false);
    server->focused = window;
    if (window && previous != window && window->activate)
        window->activate(window, true);

    struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(server->seat);
    if (keyboard && window && window->surface) {
        wlr_seat_keyboard_notify_enter(server->seat, window->surface,
                                       keyboard->keycodes, keyboard->num_keycodes,
                                       &keyboard->modifiers);
    } else if (!window || !window->surface) {
        wlr_seat_keyboard_notify_clear_focus(server->seat);
    }
}

void x12_window_hide(struct x12_window *window)
{
    struct x12_server *server = window->server;
    wlr_scene_node_set_enabled(&window->tree->node, false);
    if (server->pointer_hover == window)
        server->pointer_hover = NULL;
    if (server->pointer_grab == window) {
        server->pointer_grab = NULL;
        server->pointer_grab_buttons = 0;
    }
    if (server->focused != window)
        return;

    if (window->input && window->activate)
        window->activate(window, false);
    server->focused = NULL;
    struct wlr_scene_node *node;
    wl_list_for_each_reverse(node, &server->scene->tree.children, link) {
        struct x12_window *candidate = node->data;
        if (node->enabled && candidate && candidate->focusable) {
            x12_window_focus(candidate);
            return;
        }
    }
    wlr_seat_keyboard_notify_clear_focus(server->seat);
}
