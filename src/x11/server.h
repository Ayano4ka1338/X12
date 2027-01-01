#ifndef X12_X11_SERVER_H
#define X12_X11_SERVER_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

struct wl_event_loop;
struct x12_x11;
struct x12_drag;
struct wlr_surface;
struct x12_selection_source;
void x12_xdnd_motion(struct x12_x11 *server, struct x12_drag *drag,
                     struct wlr_surface *origin, struct x12_selection_source *source, uint32_t time);
bool x12_xdnd_drop(struct x12_x11 *server, struct x12_drag *drag);
void x12_xdnd_status(struct x12_x11 *server, struct x12_drag *drag, bool accepted);
void x12_xdnd_end(struct x12_x11 *server, struct x12_drag *drag, bool success);
struct x12_server;
struct x12_window;
struct wlr_keyboard_modifiers;
struct xkb_keymap *x12_x11_keymap(struct x12_x11 *server);

void x12_x11_flush_input(struct x12_x11 *server);
void x12_x11_modifiers(struct x12_x11 *server, const struct wlr_keyboard_modifiers *state);

const char *x12_x11_export_display(const struct x12_x11 *server);
bool x12_x11_export_ready(const struct x12_x11 *server);
bool x12_x11_export_session(struct x12_x11 *server, pid_t session_pid);
void x12_x11_bridge_focus(struct x12_window *window, bool active);
bool x12_x11_has_wm(struct x12_x11 *server);
bool x12_x11_bridge_window(struct x12_x11 *server, struct x12_window *window,
                           int width, int height, const char *title, const char *app_id,
                           bool server_decorated);
bool x12_x11_bridge_key(struct x12_window *window, uint32_t time, uint32_t code);
struct x12_window *x12_x11_root_input(struct x12_x11 *server);
void x12_x11_unbridge_window(struct x12_window *window);
void x12_x11_update_window_title(struct x12_window *window, const char *title);
void x12_x11_request_bridge_move(struct x12_window *window, int x, int y);
struct wlr_box;
void x12_x11_resize_from_edges(struct x12_window *window, const struct wlr_box *initial,
                               unsigned edges, int width, int height);
void x12_x11_resize_bridged_window(struct x12_window *window, int width, int height);

struct x12_x11 *x12_x11_create(struct x12_server *compositor);
int x12_x11_display_number(const struct x12_x11 *server);
struct x12_window *x12_x11_proxy_view(struct x12_window *window);
const char *x12_x11_frame_cursor(struct x12_window *view);
bool x12_x11_owner_events(struct x12_window *view);
void x12_x11_crossing(struct x12_window *from, struct x12_window *to,
                      uint32_t time, uint32_t modifiers);
bool x12_x11_flush_pixels(struct x12_x11 *server, bool allow_defer);
bool x12_x11_export_motion(struct x12_x11 *server, uint32_t time, double dx, double dy,
                           double raw_x, double raw_y);
void x12_x11_relative_motion(struct x12_x11 *server, uint32_t time, double dx, double dy,
                             double raw_x, double raw_y);
void x12_x11_constrain_pointer(struct x12_server *server);
void x12_x11_reset_grabs(struct x12_x11 *server);
void x12_x11_destroy(struct x12_x11 *server);

#endif
