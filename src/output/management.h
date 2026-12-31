#ifndef X12_MANAGEMENT_H
#define X12_MANAGEMENT_H

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <stdbool.h>
#include "modes.h"

struct x12_head_state {
    struct wlr_output *output;
    struct wlr_output_mode *mode;
    struct x12_mode custom;
    int x, y;
    enum wl_output_transform transform;
    float scale;
    bool enabled, adaptive;
};

bool x12_management_init(struct x12_server *server);
bool x12_configure_outputs(struct x12_server *server, const struct x12_head_state *heads,
                           size_t count, bool apply);

#endif
