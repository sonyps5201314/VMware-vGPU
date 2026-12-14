#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

static _Atomic unsigned callbacks;
static _Atomic unsigned bad;
static const NSUInteger length = 4096;

static BOOL run(id<MTLCommandQueue> q, id<MTLCommandBuffer> command,
                id<MTLBuffer> src, id<MTLBuffer> dst, unsigned byte) {
    if (!command || command.commandQueue != q || q.device != dst.device)
        return NO;
    id<MTLBlitCommandEncoder> blit = command.blitCommandEncoder;
    if (src)
        [blit copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:0 size:length];
    else
        [blit fillBuffer:dst range:NSMakeRange(0, length) value:(uint8_t)byte];
    [blit endEncoding];
    [command addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.commandQueue != q || done.status != MTLCommandBufferStatusCompleted || done.error)
            atomic_fetch_add(&bad, 1);
        atomic_fetch_add(&callbacks, 1);
    }];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted || command.error)
        return NO;
    const uint8_t *p = dst.contents;
    for (NSUInteger i = 0; i < length; ++i)
        if (p[i] != (uint8_t)byte)
            return NO;
    return YES;
}

int main(void) {
    @autoreleasepool {
        alarm(25);
        setbuf(stdout, NULL);
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        if (!d)
            return 2;
        id<MTLBuffer> a = [d newBufferWithLength:length options:MTLResourceStorageModeShared];
        id<MTLCommandQueue> x = [d newCommandQueueWithMaxCommandBufferCount:1];
        id<MTLCommandQueue> y = [d newCommandQueueWithMaxCommandBufferCount:3];
        id<MTLBuffer> b = [d newBufferWithLength:length options:MTLResourceStorageModeShared];
        if (!x || !y || x == y || !a || !b || x.device != d || y.device != d)
            return 3;
        if ([d newCommandQueue])
            return 9;
        x.label = @"primary";
        y.label = @"secondary";
        if (![x.label isEqualToString:@"primary"] || ![y.label isEqualToString:@"secondary"])
            return 4;
        printf("DEVICE_QUEUES pid=%d entry=%llu\n", getpid(), d.registryID);
        id<MTLCommandBuffer> held = x.commandBuffer;
        dispatch_semaphore_t started = dispatch_semaphore_create(0);
        dispatch_semaphore_t ready = dispatch_semaphore_create(0);
        __block id<MTLCommandBuffer> next = nil;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            dispatch_semaphore_signal(started);
            next = x.commandBuffer;
            dispatch_semaphore_signal(ready);
        });
        dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
        if (!run(y, y.commandBuffer, nil, b, 178) ||
            !dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC)))
            return 5;
        for (unsigned i = 0; i < 96; ++i) {
            @autoreleasepool {
                if (!run(y, y.commandBuffer, nil, b, 178))
                    return 9;
            }
        }
        printf("QUEUE_DELAY later=96\n");
        if (!run(x, held, b, a, 178) ||
            dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)))
            return 6;
        if (!run(x, next, nil, a, 46) || !run(y, y.commandBuffer, a, b, 46))
            return 7;
        printf("QUEUE_HANDOFF held=1 transfers=2 bytes=%lu\n", (unsigned long)(length * 2));
        dispatch_apply(2, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t index) {
            id<MTLCommandQueue> q = index ? y : x;
            id<MTLBuffer> target = index ? b : a;
            for (unsigned i = 0; i < 256; ++i) {
                @autoreleasepool {
                    if (!run(q, q.commandBuffer, nil, target, i + index * 107)) {
                        atomic_fetch_add(&bad, 1);
                        return;
                    }
                }
            }
        });
        printf("QUEUE_PARALLEL rounds=256 callbacks=%u errors=%u checked=%lu\n",
               atomic_load(&callbacks), atomic_load(&bad), (unsigned long)length * 612);
        return atomic_load(&callbacks) == 612 && !atomic_load(&bad) ? 0 : 8;
    }
}
