#ifndef X12_NVIDIA_H
#define X12_NVIDIA_H

#include "modes.h"
#include <stddef.h>
#include <pixman.h>
#include <stdint.h>

struct x12_nvidia;
struct x12_upload;
struct x12_upload *x12_nvidia_import(struct x12_nvidia *nv, void *data, size_t bytes);
void x12_nvidia_unimport(struct x12_nvidia *nv, struct x12_upload *upload);
struct x12_nvidia *x12_nvidia_open(bool probe, struct x12_modes *modes);
enum x12_present_result {
    X12_PRESENT_FAILED,
    X12_PRESENT_QUEUED,
    X12_PRESENT_BUSY,
};
enum x12_present_result x12_nvidia_present(struct x12_nvidia *nv, const void *pixels, size_t stride,
                        const pixman_region32_t *damage, const struct x12_upload *upload);
void x12_nvidia_close(struct x12_nvidia *nv);

#endif
