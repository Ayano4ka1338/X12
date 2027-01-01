#ifndef X12_PIXELS_H
#define X12_PIXELS_H

#include <stdint.h>
#include <wlr/types/wlr_buffer.h>

struct x12_pixel_map {
    void *data;
    size_t stride;
    uint32_t format;
};

bool x12_pixels_shm(struct wlr_buffer *buffer, struct wlr_shm_attributes *attrs);
bool x12_pixels_dmabuf(struct wlr_buffer *buffer, struct wlr_dmabuf_attributes *attrs);
/* Borrow a packed image until x12_pixels_end(). Writes are restricted to
 * XRGB8888 capture targets. A failed request never leaves an open map. */
bool x12_pixels_read(struct wlr_buffer *buffer, struct x12_pixel_map *map);
bool x12_pixels_write(struct wlr_buffer *buffer, struct x12_pixel_map *map);
void x12_pixels_end(struct wlr_buffer *buffer);

/* Release one consumer lock on a submitted frame or capture target. */
void x12_buffer_unlock(struct wlr_buffer *buffer);

struct x12_pixels {
    struct wlr_buffer buffer;
    unsigned owners;
    bool private_mapping;
    uint32_t format;
    uint32_t *data;
};

const struct x12_pixels *x12_pixels_from_buffer(struct wlr_buffer *buffer);

/* Retain an owned X12 image without borrowing a protocol buffer lock. */
struct x12_pixels *x12_pixels_retain_buffer(struct wlr_buffer *buffer);

/* Drawable owners may share a snapshot. Scene readers hold buffer locks. */
struct x12_pixels *x12_pixels_ref(struct x12_pixels *pixels);
void x12_pixels_unref(struct x12_pixels *pixels);
bool x12_pixels_writable(const struct x12_pixels *pixels);

/* Fill data before handing the buffer to the scene. The scene keeps a reference. */
struct x12_pixels *x12_pixels_create(int width, int height);
/* Map a shared display page. The last buffer reader releases the mapping. */
struct x12_pixels *x12_pixels_map(int width, int height, int fd);

#endif
