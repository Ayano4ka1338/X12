#ifndef X12_OUTPUT_DAMAGE_H
#define X12_OUTPUT_DAMAGE_H

#include <pixman.h>
#include <stddef.h>
#include <string.h>

static inline void x12_copy_damage(void *dst, size_t dst_stride, const void *src,
                                   size_t src_stride, const pixman_region32_t *damage)
{
    int count;
    const pixman_box32_t *boxes = pixman_region32_rectangles(damage, &count);
    for (int i = 0; i < count; ++i) {
        size_t offset = boxes[i].x1 * sizeof(uint32_t);
        size_t length = (boxes[i].x2 - boxes[i].x1) * sizeof(uint32_t);
        for (int y = boxes[i].y1; y < boxes[i].y2; ++y)
            memcpy((uint8_t *)dst + y * dst_stride + offset,
                   (const uint8_t *)src + y * src_stride + offset, length);
    }
}

#endif
