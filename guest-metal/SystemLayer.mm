#import "Workload.h"
#import <CoreGraphics/CoreGraphics.h>
#include <cstdio>
#include <unistd.h>

int main() {
    @autoreleasepool {
        alarm(10);
        std::fprintf(stderr, "METAL_APP pid=%d\n", getpid());
        @try {
            auto display = CGMainDisplayID();
            id<MTLDevice> associated = CGDirectDisplayCopyCurrentMetalDevice(display);
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            std::fprintf(stderr, "SYSTEM_SCREEN display=%u associated=%llu primary=%llu\n",
                         display, associated.registryID, device.registryID);
            id<MTLCommandQueue> queue = [device newCommandQueue];
            if (!queue || drawLayer(queue, 87, 3) != 3) {
                std::fprintf(stderr, "LAYER_ERROR 默认设备绘制失败\n");
                return 1;
            }
        } @catch (NSException *exception) {
            std::fprintf(stderr, "LAYER_ERROR %s\n", exception.reason.UTF8String);
            return 2;
        }
        std::fprintf(stderr, "METAL_WORK_DONE\n");
    }
    return 0;
}
