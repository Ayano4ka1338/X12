#ifndef X12_X11_SERVER_H
#define X12_X11_SERVER_H

struct wl_event_loop;
struct x12_x11;
struct x12_server;

struct x12_x11 *x12_x11_create(struct x12_server *compositor);
int x12_x11_display_number(const struct x12_x11 *server);
void x12_x11_destroy(struct x12_x11 *server);

#endif
