#ifndef X12_X11_COLORS_H
#define X12_X11_COLORS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct x11_rgb {
    uint16_t red, green, blue;
};

struct x11_rgb x11_rgb_from_pixel(uint32_t pixel);
uint32_t x11_rgb_to_pixel(struct x11_rgb color);
bool x11_rgb_lookup(const char *name, size_t length, struct x11_rgb *color);

#endif
