#ifndef X12_DETECT_H
#define X12_DETECT_H

#include <stdbool.h>

struct x12_gpu {
    char driver[64];
    char card[32];
    bool direct_nvidia;
};

struct x12_gpu x12_detect_gpu(const char *sysfs);

#endif
