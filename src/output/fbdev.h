#ifndef X12_FBDEV_H
#define X12_FBDEV_H

#include "modes.h"
#include <wayland-server-core.h>

struct x12_server;
struct x12_fbdev;

struct x12_fbdev *x12_fbdev_create(struct x12_server *server, struct wl_event_loop *loop, bool nvidia);
void x12_fbdev_recycle(struct x12_fbdev *fbdev);
bool x12_fbdev_failed(const struct x12_fbdev *fbdev);
bool x12_fbdev_add_output(struct x12_fbdev *fbdev);
const struct x12_modes *x12_fbdev_modes(struct x12_fbdev *fbdev);
bool x12_fbdev_set_mode(struct x12_fbdev *fbdev, struct x12_mode mode);
bool x12_change_vt(struct x12_server *server, unsigned vt);
void x12_fbdev_destroy(struct x12_fbdev *fbdev);

#endif
