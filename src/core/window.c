#include "window.h"
#include "../output/scene.h"
#include <wlr/types/wlr_seat.h>

bool x12_window_init(struct x12_window *window, struct x12_server *server,
                     struct wlr_surface *surface)
{
    window->server = server;
    window->surface = surface;
    window->focusable = true;
    window->tree = wlr_scene_tree_create(server->windows);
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
    if (window->raise)
        window->raise(window);
    else if (!window->x11_proxy)
        x12_scene_stack(&window->tree->node, NULL, X12_ABOVE);
    x12_window_set_focus(window->server, window);
}

void x12_window_set_focus(struct x12_server *server, struct x12_window *window)
{
    if (server->layer_keyboard)
        window = server->layer_keyboard;
    struct x12_window *previous = server->focused;
    if (previous && previous != window && previous->activate)
        previous->activate(previous, false);
    server->focused = window;
    if (window && previous != window && window->activate)
        window->activate(window, true);

    struct wlr_keyboard *keyboard = server->seat->keyboard_state.keyboard;
    /* Seat focus also routes selection offers on pointer-only seats. */
    if (window && window->surface) {
        const struct wlr_keyboard_modifiers idle = {0};
        wlr_seat_keyboard_notify_enter(server->seat, window->surface,
                                       keyboard ? keyboard->keycodes : NULL,
                                       keyboard ? keyboard->num_keycodes : 0,
                                       keyboard ? &keyboard->modifiers : &idle);
    } else {
        wlr_seat_keyboard_notify_clear_focus(server->seat);
    }
}

bool x12_window_begin_interactive(struct x12_window *window, uint32_t edges,
                                  uint32_t button)
{
    struct x12_server *server = window->server;
    if (server->interactive_window || server->pointer_grab ||
        !window->begin_interactive || !window->begin_interactive(window, edges))
        return false;
    server->interactive_window = window;
    server->interactive_button = button;
    x12_window_focus(window);
    return true;
}

void x12_window_end_interactive(struct x12_server *server)
{
    struct x12_window *window = server->interactive_window;
    server->interactive_window = NULL;
    server->interactive_button = 0;
    if (window && window->end_interactive)
        window->end_interactive(window);
}

void x12_window_hide(struct x12_window *window)
{
    struct x12_server *server = window->server;
    if (server->interactive_window == window)
        x12_window_end_interactive(server);
    wlr_scene_node_set_enabled(&window->tree->node, false);
    if (server->pointer_hover == window)
        server->pointer_hover = NULL;
    if (server->pointer_grab == window) {
        server->pointer_grab = NULL;
        server->pointer_grab_buttons = 0;
    }
    if (server->focused != window)
        return;

    if (window->activate)
        window->activate(window, false);
    server->focused = NULL;
    struct wlr_scene_node *node;
    wl_list_for_each_reverse(node, &server->windows->children, link) {
        struct x12_window *candidate = node->data;
        if (node->enabled && candidate && candidate->focusable) {
            x12_window_focus(candidate);
            return;
        }
    }
    wlr_seat_keyboard_notify_clear_focus(server->seat);
}
