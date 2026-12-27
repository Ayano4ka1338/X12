#ifndef X12_NVIDIA_H
#define X12_NVIDIA_H

#include "modes.h"
#include <stddef.h>
#include <stdint.h>

struct x12_nvidia;
struct x12_nvidia *x12_nvidia_open(bool probe, struct x12_modes *modes);
bool x12_nvidia_present(struct x12_nvidia *nv, const void *pixels, size_t stride);
void x12_nvidia_close(struct x12_nvidia *nv);

#endif
