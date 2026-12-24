#ifndef X12_FBDEV_H
#define X12_FBDEV_H

#include <stdbool.h>
#include <wayland-server-core.h>

struct x12_server;
struct x12_fbdev;

struct x12_fbdev *x12_fbdev_create(struct x12_server *server, struct wl_event_loop *loop);
bool x12_fbdev_add_output(struct x12_fbdev *fbdev);
void x12_fbdev_destroy(struct x12_fbdev *fbdev);

#endif
