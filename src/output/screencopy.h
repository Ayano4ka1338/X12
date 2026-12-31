#ifndef X12_SCREENCOPY_H
#define X12_SCREENCOPY_H

#include <stdbool.h>
struct x12_server;
struct wlr_output;
struct wlr_output_state;

bool x12_screencopy_init(struct x12_server *server);
bool x12_capture_clean_frame(struct wlr_output *output, struct wlr_output_state *state);

#endif
