#ifndef X12_PIXELS_H
#define X12_PIXELS_H

#include <stdint.h>
#include <wlr/types/wlr_buffer.h>

struct x12_pixels {
    struct wlr_buffer buffer;
    uint32_t format;
    uint32_t data[];
};

/* Fill data before handing the buffer to the scene. The scene keeps a reference. */
struct x12_pixels *x12_pixels_create(int width, int height);

#endif
