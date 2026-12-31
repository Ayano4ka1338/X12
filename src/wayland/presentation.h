#ifndef X12_PRESENTATION_H
#define X12_PRESENTATION_H

#include <stdbool.h>
#include <time.h>
#include <wayland-server-core.h>

struct x12_server;
struct wlr_scene_output;
struct wlr_output;
struct wlr_surface;

struct x12_presentation {
    struct wlr_output *output;
    struct wl_list submitted;
    struct wl_listener present;
};

bool x12_presentation_init(struct x12_server *server);
void x12_presentation_complete(struct x12_presentation *timing, uint32_t sequence,
                               const struct timespec *when, uint32_t refresh,
                               uint64_t counter, uint32_t flags);
void x12_presentation_attach(struct x12_presentation *timing, struct wlr_output *output);
void x12_presentation_finish(struct x12_presentation *timing);
void x12_presentation_frame(struct x12_presentation *timing, struct wlr_scene_output *scene,
                            struct wlr_surface *cursor, bool submitted);

#endif
