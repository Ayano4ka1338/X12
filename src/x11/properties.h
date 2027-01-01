#ifndef X12_X11_PROPERTIES_H
#define X12_X11_PROPERTIES_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-util.h>

enum {
    X11_MAX_PROPERTIES = 128,
    X11_MAX_PROPERTY_BYTES = 32 * 1024 * 1024,
    X11_MAX_WINDOW_PROPERTY_BYTES = X11_MAX_PROPERTY_BYTES + 256 * 1024,
};

struct x11_property {
    struct wl_list link;
    uint32_t atom, type;
    uint8_t format;
    size_t size;
    size_t *usage;
    uint8_t value[];
};

struct x11_property *x11_property_find(struct wl_list *properties, uint32_t atom);
void x11_property_remove(struct x11_property *property);
void x11_properties_clear(struct wl_list *properties);
int x11_property_change(size_t *usage, struct wl_list *properties, uint32_t atom, uint32_t type,
                        uint8_t format, uint8_t mode, const uint8_t *value, size_t size);
void x11_property_copy(uint8_t *destination, const uint8_t *source, size_t size,
                       uint8_t format, bool big_endian);

#endif
