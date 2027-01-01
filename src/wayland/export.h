#ifndef X12_WAYLAND_EXPORT_H
#define X12_WAYLAND_EXPORT_H
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include "../core/input_event.h"

struct x12_x11;
struct x12_server;
struct x12_export;
struct x12_pixels;
struct wl_event_loop;

struct x12_export *x12_export_create(struct x12_x11 *x11, struct wl_event_loop *loop, struct x12_server *local, pid_t session_pid);
const char *x12_export_display(const struct x12_export *bridge);
bool x12_export_ready(const struct x12_export *bridge);
bool x12_export_can_confine(const struct x12_export *bridge);
void x12_export_move(struct x12_export *bridge, uint32_t id, uint32_t time, double x, double y);
void x12_export_confine(struct x12_export *bridge, uint32_t id);
void x12_export_reset_input(struct x12_export *bridge);
bool x12_export_frame(struct x12_export *bridge, uint32_t id, int width, int height, uint64_t generation);
void x12_export_schedule(struct x12_export *bridge);
void x12_export_destroy(struct x12_export *bridge);
void x12_export_overlay(struct x12_export *bridge, uint32_t id, int width, int height,
                        uint64_t generation, int x, int y, bool keyboard);
void x12_export_window(struct x12_export *bridge, uint32_t id, int width, int height,
                       const char *title, const char *app_id, uint64_t generation,
                       uint32_t parent_id, int x, int y);
void x12_x11_export_refresh(struct x12_x11 *x11, struct x12_export *bridge);
void x12_x11_export_restore(struct x12_x11 *x11);
struct x12_pixels *x12_export_acquire_page(struct x12_export *bridge, uint32_t id, int width, int height);
const struct x12_pixels *x12_x11_export_page(struct x12_x11 *server, uint32_t id, int width, int height);
bool x12_x11_export_draw(struct x12_x11 *x11, uint32_t id, uint32_t *data, int width, int height);
void x12_x11_export_resize(struct x12_x11 *x11, uint32_t id, int width, int height);
struct x12_window_hints {
    int min_width, min_height, max_width, max_height;
    uint32_t parent;
    bool undecorated, floating, fullscreen;
};
struct x12_window_hints x12_x11_export_hints(struct x12_x11 *server, uint32_t id);
bool x12_x11_export_captured(struct x12_x11 *server);
void x12_x11_export_min_size(struct x12_x11 *x11, uint32_t id, int *width, int *height);
void x12_x11_export_focus(struct x12_x11 *x11, uint32_t id);
void x12_x11_export_dismiss(struct x12_x11 *x11, uint32_t id);
void x12_x11_export_close(struct x12_x11 *x11, uint32_t id);
void x12_x11_export_input(struct x12_x11 *x11, uint32_t id, enum x12_input_kind kind, uint32_t time,
                          uint32_t code, bool pressed, double x, double y, uint32_t mods, unsigned buttons);
#endif
