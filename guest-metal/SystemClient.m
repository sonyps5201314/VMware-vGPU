#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int work(id<MTLDevice> device) {
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue)
        return 3;
    const NSUInteger length = 16384;
    id<MTLBuffer> source = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
    id<MTLBuffer> target = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
    if (!source || !target)
        return 4;
    for (unsigned i = 0; i < 3; ++i) {
        @autoreleasepool {
            uint8_t *bytes = source.contents;
            for (NSUInteger j = 0; j < length; ++j)
                bytes[j] = (uint8_t)(i * 79 + j * 11 + (j >> 8));
            memset(target.contents, 0, length);
            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
            if (!blit)
                return 5;
            [blit copyFromBuffer:source sourceOffset:0 toBuffer:target destinationOffset:0 size:length];
            [blit endEncoding];
            [cmd commit];
            [cmd waitUntilCompleted];
            if (cmd.status != MTLCommandBufferStatusCompleted || cmd.error ||
                memcmp(target.contents, bytes, length))
                return 6;
        }
    }
    printf("SYSTEM_COPY bytes=%lu commands=3\n", (unsigned long)length * 3);
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const BOOL hold = argc == 2 && !strcmp(argv[1], "--hold");
        if (!hold && argc != 1)
            return 1;
        alarm(hold ? 90 : 8);
        setbuf(stdout, NULL);
        printf("SYSTEM_CLIENT pid=%d\n", getpid());
        @try {
            NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
            printf("SYSTEM_COUNT devices=%lu\n", (unsigned long)devices.count);
            for (id<MTLDevice> device in devices)
                printf("SYSTEM_DEVICE id=%llu name=%s\n", device.registryID, device.name.UTF8String);
            id<MTLDevice> primary = MTLCreateSystemDefaultDevice();
            printf("SYSTEM_DEFAULT id=%llu\n", primary.registryID);
            if (devices.count != 1 || !primary || primary.registryID != devices.firstObject.registryID)
                return 2;
            if (hold) {
                if ([primary newCommandQueue])
                    return 8;
                printf("SYSTEM_HELD entry=%llu pid=%d\n", primary.registryID, getpid());
                if (getchar() != 'G')
                    return 9;
                printf("SYSTEM_RESUME entry=%llu pid=%d\n", primary.registryID, getpid());
            }
            return work(primary);
        } @catch (NSException *exception) {
            fprintf(stderr, "SYSTEM_EXCEPTION %s %s\n", exception.name.UTF8String,
                    exception.reason.UTF8String);
            return 7;
        }
    }
}
