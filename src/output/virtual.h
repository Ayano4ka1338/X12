#ifndef X12_VIRTUAL_H
#define X12_VIRTUAL_H

#include <stdbool.h>
#include <pixman.h>
struct wl_event_loop;
struct wlr_backend;
struct wlr_output;
struct x12_parent;

/* One page each for rendering, queued presentation and GPU access. */
enum { X12_OUTPUT_PAGES = 3 };
struct wlr_output *x12_virtual_nested(struct wlr_backend *backend, struct x12_parent *parent);
void x12_virtual_complete(struct wlr_output *output, bool presented);

struct wlr_backend *x12_virtual_create(struct wl_event_loop *loop);
struct wlr_output *x12_virtual_add(struct wlr_backend *backend, int width, int height);
struct x12_pixels *x12_virtual_acquire(struct wlr_output *output,
        const pixman_region32_t *changed, pixman_region32_t *repaint);
void x12_virtual_invalidate(struct wlr_output *output);
bool x12_is_virtual(const struct wlr_output *output);

#endif
