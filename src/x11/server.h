#ifndef X12_X11_SERVER_H
#define X12_X11_SERVER_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

struct wl_event_loop;
struct x12_x11;
struct x12_server;
struct x12_window;

const char *x12_x11_export_display(const struct x12_x11 *server);
bool x12_x11_export_ready(const struct x12_x11 *server);
bool x12_x11_export_session(struct x12_x11 *server, pid_t session_pid);
void x12_x11_flush_pixels(struct x12_x11 *server);
void x12_x11_bridge_focus(struct x12_window *window, bool active);
bool x12_x11_has_wm(struct x12_x11 *server);
bool x12_x11_bridge_window(struct x12_x11 *server, struct x12_window *window,
                           int width, int height, const char *title, const char *app_id,
                           bool server_decorated);
bool x12_x11_bridge_key(struct x12_window *window, uint32_t time, uint32_t code);
struct x12_window *x12_x11_root_input(struct x12_x11 *server);
void x12_x11_unbridge_window(struct x12_window *window);
void x12_x11_update_window_title(struct x12_window *window, const char *title);
void x12_x11_move_bridged_window(struct x12_window *window, int x, int y);
void x12_x11_resize_bridged_window(struct x12_window *window, int width, int height);

struct x12_x11 *x12_x11_create(struct x12_server *compositor);
int x12_x11_display_number(const struct x12_x11 *server);
void x12_x11_reset_grabs(struct x12_x11 *server);
void x12_x11_destroy(struct x12_x11 *server);

#endif
