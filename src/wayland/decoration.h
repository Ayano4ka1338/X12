#ifndef X12_DECORATION_H
#define X12_DECORATION_H

#include <stdbool.h>

struct x12_server;
struct wlr_xdg_toplevel;

bool x12_decoration_init(struct x12_server *server);
bool x12_server_decorated(struct wlr_xdg_toplevel *toplevel);

#endif
