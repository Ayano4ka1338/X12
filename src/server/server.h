#ifndef X12_SERVER_H
#define X12_SERVER_H

#include "../input/cursor.h"
#include "../input/scroll.h"
#include "../wayland/selection.h"
#include "../output/layout.h"
#include <sys/types.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_scene.h>

struct wlr_xdg_popup;
struct xkb_keymap;

struct x12_server {
    struct wl_display *display;
    struct wlr_backend *backend;
    struct x12_x11 *x11;
    struct wlr_session *session;
    struct x12_fbdev *direct;
    struct x12_parent *parent;
    unsigned presentation_requests;
    const char *cursor_name;
    struct wlr_renderer *renderer;
    struct wlr_allocator *allocator;
    struct wlr_scene *scene;
    struct wlr_scene_tree *windows, *layers[4];
    struct wl_list layer_surfaces;
    struct wl_signal workarea_changed;
    struct wl_listener layer_layout_change;
    struct x12_window *layer_keyboard;
    struct wlr_scene_buffer *screen_saver;
    struct x12_layout layout;
    struct wl_list output_managers;
    uint32_t output_serial;
    struct wl_listener layout_changed;
    struct wlr_seat *seat;
    struct wlr_keyboard_modifiers modifiers;
    struct wl_list decoration_managers;
    bool server_decorations;
    struct x12_cursor cursor;
    struct wlr_surface *cursor_surface;
    struct wl_list relatives, constraints;
    struct x12_constraint *constraint;
    struct wl_listener pointer_focus, constraint_keyboard_focus;
    const void *absolute_device;
    double absolute_x, absolute_y;
    double capture_scale;
    struct x12_window *focused, *pointer_grab, *keyboard_grab, *pointer_hover;
    unsigned pointer_grab_buttons;
    struct x12_window *interactive_window;
    uint32_t interactive_button;
    double pointer_grab_x, pointer_grab_y;
    struct x12_scroll scroll[2];
    struct x12_wheel legacy_wheel[2];
    unsigned axis_sources;
    bool pointer_frame_pending;
    unsigned next_window;
    unsigned output_count;
    struct wl_list pointers, keyboards, terminals;
    struct wl_event_source *terminal_timer;
    const char *terminal_socket;
    bool nested_wayland;
    struct wl_listener backend_destroy, new_output, new_toplevel, new_popup, new_input;
    struct wl_listener request_cursor;
    struct x12_selection primary, clipboard;
    struct x12_drag *drag;
    struct wlr_scene_node *drag_icon;
    struct wl_listener session_input_active;
};

void x12_wayland_set_window_manager(struct x12_server *server, bool present);
bool x12_screen_saver_set(struct x12_server *server, bool active);

int x12_spawn_session_program(pid_t *pid, char *const args[]);

bool x12_terminal_init(struct x12_server *server, const char *socket, bool autostart);
void x12_terminal_reap(struct x12_server *server);
bool x12_terminal_open(struct x12_server *server);
void x12_terminal_finish(struct x12_server *server);

uint32_t *x12_output_capture(struct x12_server *server, struct wlr_box area);
void x12_output_repaint(struct wlr_output *output);
bool x12_output_init(struct x12_server *server);
bool x12_input_set_keymap(struct x12_server *server, struct xkb_keymap *map);
bool x12_input_init(struct x12_server *server);
void x12_pointer_recheck(struct x12_server *server, uint32_t time);
void x12_update_cursor(struct x12_server *server);
void x12_pointer_motion(struct x12_server *server, uint32_t time);
bool x12_wayland_init(struct x12_server *server);
bool x12_layer_init(struct x12_server *server);
void x12_output_get_workarea(struct x12_server *server, struct wlr_output *output,
                             struct wlr_box *box);
void x12_output_set_workarea(struct wlr_output *output, const struct wlr_box *box);
bool x12_wayland_attach_popup(struct x12_server *server, struct wlr_scene_tree *parent,
                              struct wlr_xdg_popup *popup);
struct wlr_box x12_popup_bounds(struct x12_server *server, double x, double y);
void x12_fit_popup(struct wlr_box *box, const struct wlr_box *bounds);

#endif
