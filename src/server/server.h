#ifndef X12_SERVER_H
#define X12_SERVER_H

#include <sys/types.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/types/wlr_scene.h>

struct wlr_xdg_popup;
struct xkb_keymap;

struct x12_server {
    struct wl_display *display;
    struct wlr_backend *backend;
    struct x12_x11 *x11;
    struct wlr_session *session;
    struct x12_fbdev *direct;
    const char *cursor_name;
    struct wlr_renderer *renderer;
    struct wlr_allocator *allocator;
    struct wlr_scene *scene;
    struct wlr_scene_tree *windows, *layers[4];
    struct wl_list layer_surfaces;
    struct wl_signal workarea_changed;
    struct wl_listener layer_layout_change;
    struct x12_window *layer_keyboard;
    struct wlr_scene_rect *screen_saver;
    struct wlr_output_layout *layout;
    struct wlr_output_manager_v1 *output_manager;
    struct wl_listener layout_changed, test_outputs, apply_outputs;
    struct wlr_scene_output_layout *scene_layout;
    struct wlr_seat *seat;
    struct wlr_xdg_decoration_manager_v1 *decorations;
    struct wlr_server_decoration_manager *legacy_decorations;
    struct wlr_cursor *cursor;
    struct wlr_surface *cursor_surface;
    struct wl_listener cursor_surface_destroy;
    struct wlr_relative_pointer_manager_v1 *relative_pointer;
    struct wlr_pointer_constraints_v1 *constraints;
    struct wlr_pointer_constraint_v1 *constraint;
    struct wl_listener new_constraint, pointer_focus, constraint_keyboard_focus;
    struct wl_listener constraint_destroy, constraint_region;
    struct wlr_input_device *absolute_device;
    double absolute_x, absolute_y;
    double capture_scale;
    struct wlr_xcursor_manager *cursor_manager;
    struct x12_window *focused, *pointer_grab, *keyboard_grab, *pointer_hover;
    unsigned pointer_grab_buttons;
    struct x12_window *interactive_window;
    uint32_t interactive_button;
    double pointer_grab_x, pointer_grab_y;
    double scroll_remainder[2];
    unsigned next_window;
    unsigned output_count;
    unsigned pointer_count;
    struct wl_list keyboards, terminals;
    struct wl_event_source *terminal_timer;
    const char *terminal_socket;
    bool nested_wayland;
    struct wl_listener backend_destroy, new_output, new_toplevel, new_popup, new_input, new_decoration;
    struct wl_listener motion, absolute, button, axis, frame, request_cursor;
    struct wl_listener request_selection, request_primary_selection, session_input_active;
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
