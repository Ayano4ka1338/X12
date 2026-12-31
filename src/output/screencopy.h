#ifndef X12_SCREENCOPY_H
#define X12_SCREENCOPY_H

#include <stdbool.h>
#include <stddef.h>
#include <wayland-util.h>

struct wlr_box;
struct wlr_buffer;
struct wlr_renderer;
struct x12_server;
struct wlr_output;
struct wlr_output_state;

struct x12_copies {
    struct wl_list clean;
    const struct x12_layer_snapshot *patch; /* Only during output commit. */
};

struct x12_copies *x12_output_copies(struct wlr_output *output);
bool x12_screencopy_clip(struct x12_copies *copies, struct wlr_box *cursor);
bool x12_read_frame(struct wlr_renderer *renderer, struct wlr_buffer *source,
                    const struct wlr_box *box, void *dst, size_t stride);
bool x12_screencopy_init(struct x12_server *server);
bool x12_capture_clean_frame(struct wlr_output *output, struct wlr_output_state *state);

#endif
