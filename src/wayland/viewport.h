#ifndef X12_VIEWPORT_H
#define X12_VIEWPORT_H

#include <stdbool.h>

struct wl_display;
struct wlr_surface_state;
struct wlr_fbox;

bool x12_viewporter_init(struct wl_display *display);
void x12_viewport_source(const struct wlr_surface_state *state, struct wlr_fbox *box);

#endif
