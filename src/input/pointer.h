#ifndef X12_POINTER_H
#define X12_POINTER_H

#include <stdbool.h>
#include <stdint.h>

struct x12_server;
struct wlr_seat;
void x12_seat_button(struct wlr_seat *seat, uint32_t time, uint32_t code, bool pressed);
void x12_seat_motion(struct wlr_seat *seat, uint32_t time, double x, double y);
void x12_seat_axis(struct x12_server *server, uint32_t time, unsigned axis, double delta,
                   int units, unsigned source, unsigned direction);
void x12_seat_frame(struct x12_server *server);
void x12_pointer_absolute(struct x12_server *server, const void *device,
                          uint32_t time, double x, double y);
void x12_pointer_button(struct x12_server *server, uint32_t time, uint32_t code, bool pressed);
void x12_pointer_axis(struct x12_server *server, uint32_t time, unsigned orientation,
                      double delta, int discrete, unsigned source, unsigned direction);
void x12_pointer_frame(struct x12_server *server);

#endif
