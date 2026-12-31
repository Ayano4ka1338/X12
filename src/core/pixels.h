#ifndef X12_PIXELS_H
#define X12_PIXELS_H

#include <stdint.h>
#include <wlr/types/wlr_buffer.h>

struct x12_pixels {
    struct wlr_buffer buffer;
    unsigned owners;
    uint32_t format;
    uint32_t *data;
};

const struct x12_pixels *x12_pixels_from_buffer(struct wlr_buffer *buffer);

/* Drawable owners may share a snapshot. Scene readers hold buffer locks. */
struct x12_pixels *x12_pixels_ref(struct x12_pixels *pixels);
void x12_pixels_unref(struct x12_pixels *pixels);
bool x12_pixels_writable(const struct x12_pixels *pixels);

/* Fill data before handing the buffer to the scene. The scene keeps a reference. */
struct x12_pixels *x12_pixels_create(int width, int height);
/* Map a shared display page. The last buffer reader releases the mapping. */
struct x12_pixels *x12_pixels_map(int width, int height, int fd);

#endif
