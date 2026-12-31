#ifndef X12_WAYLAND_POINTER_H
#define X12_WAYLAND_POINTER_H

#include <stdbool.h>
#include <stdint.h>

struct wl_client;
struct x12_server;
bool x12_pointer_protocols_init(struct x12_server *);
bool x12_relative_subscribed(struct x12_server *, struct wl_client *);
void x12_relative_motion(struct x12_server *, uint64_t usec, double dx, double dy,
                         double raw_x, double raw_y);
void x12_constraint_update(struct x12_server *);
bool x12_pointer_locked(struct x12_server *);
bool x12_constrain_motion(struct x12_server *, double *dx, double *dy);

#endif
