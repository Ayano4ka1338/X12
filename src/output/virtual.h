#ifndef X12_VIRTUAL_H
#define X12_VIRTUAL_H

#include <stdbool.h>
struct wl_event_loop;
struct wlr_backend;
struct wlr_output;

struct wlr_backend *x12_virtual_create(struct wl_event_loop *loop);
struct wlr_output *x12_virtual_add(struct wlr_backend *backend, int width, int height);
struct x12_pixels *x12_virtual_acquire(struct wlr_output *output);
bool x12_is_virtual(const struct wlr_output *output);

#endif
