#include "../src/output/detect.h"
#include <stdio.h>

int main(int argc, char **argv)
{
    struct x12_gpu gpu = x12_detect_gpu(argc > 1 ? argv[1] : "/sys");
    printf("%s %s\n", gpu.driver[0] ? gpu.driver : "unknown",
           gpu.direct_nvidia ? "vulkan" : "kms");
    return 0;
}
