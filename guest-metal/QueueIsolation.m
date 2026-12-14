#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static BOOL fill(id<MTLCommandQueue> queue, id<MTLBuffer> buffer, uint8_t value) {
    id<MTLCommandBuffer> command = queue.commandBuffer;
    id<MTLBlitCommandEncoder> encoder = command.blitCommandEncoder;
    if (!encoder)
        return NO;
    [encoder fillBuffer:buffer range:NSMakeRange(0, buffer.length) value:value];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted || command.error)
        return NO;
    const uint8_t *bytes = buffer.contents;
    for (NSUInteger i = 0; i < buffer.length; ++i)
        if (bytes[i] != value)
            return NO;
    return YES;
}

static BOOL failed(id<MTLCommandBuffer> cb, unsigned index) {
    __block unsigned callbacks = 0;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.status == MTLCommandBufferStatusError &&
            [done.error.domain isEqualToString:MTLCommandBufferErrorDomain] &&
            done.error.code == MTLCommandBufferErrorInternal)
            ++callbacks;
    }];
    [cb commit];
    [cb waitUntilCompleted];
    printf("QUEUE_ERROR index=%u callbacks=%u status=%ld code=%ld\n", index, callbacks,
           (long)cb.status, (long)cb.error.code);
    return callbacks == 1 && cb.status == MTLCommandBufferStatusError && cb.error &&
           cb.error.code == MTLCommandBufferErrorInternal;
}

static BOOL drawLine(id<MTLCommandQueue> queue, id<MTLBuffer> buffer, IOSurfaceRef image) {
    id<MTLDevice> device = queue.device;
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 segment(uint id [[vertex_id]]) { return float4(id ? 1.0 : -1.0,0,0,1); }\n"
        "fragment float4 ink() { return float4(1,0,0,1); }\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    if (!library || error)
        return NO;
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:@"segment"];
    desc.fragmentFunction = [library newFunctionWithName:@"ink"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline || error)
        return NO;
    MTLTextureDescriptor *texture = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:128 mipmapped:NO];
    texture.storageMode = MTLStorageModeManaged;
    texture.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:texture iosurface:image plane:0];
    if (!target || IOSurfaceLock(image, 0, NULL))
        return NO;
    memset(IOSurfaceGetBaseAddress(image), 0x5a, 1024 * 128);
    uint32_t seed = 0;
    if (IOSurfaceUnlock(image, 0, &seed))
        return NO;
    id<MTLCommandBuffer> render = queue.commandBuffer;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> encoder = [render renderCommandEncoderWithDescriptor:pass];
    if (!encoder)
        return NO;
    [encoder setRenderPipelineState:pipeline];
    [encoder drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:2];
    [encoder endEncoding];

    // 当前后端只接受三角形。失去该会话后，原队列中已经编码的下一条命令也必须唤醒等待者。
    id<MTLCommandBuffer> pending = queue.commandBuffer;
    id<MTLBlitCommandEncoder> blit = pending.blitCommandEncoder;
    [blit fillBuffer:buffer range:NSMakeRange(0, buffer.length) value:0xe3];
    [blit endEncoding];
    if (!failed(render, 0) || !failed(pending, 1))
        return NO;
    if (IOSurfaceGetSeed(image) != seed || IOSurfaceLock(image, kIOSurfaceLockReadOnly, NULL))
        return NO;
    const uint8_t *bytes = IOSurfaceGetBaseAddress(image);
    BOOL same = YES;
    for (NSUInteger i = 0; i < 1024 * 128; ++i)
        same &= bytes[i] == 0x5a;
    if (IOSurfaceUnlock(image, kIOSurfaceLockReadOnly, NULL))
        return NO;
    bytes = buffer.contents;
    for (NSUInteger i = 0; i < buffer.length; ++i)
        same &= bytes[i] == 0x31;
    printf("QUEUE_UNCHANGED surface=131072 buffer=%lu same=%d\n",(unsigned long)buffer.length,same);
    return same && ![device newCommandQueue] &&
        ![device newBufferWithLength:256 options:MTLResourceStorageModeShared];
}

static BOOL synchronizeQueue(id<MTLCommandQueue> queue, BOOL blit) {
    id<MTLCommandBuffer> cb = queue.commandBuffer;
    if (blit) {
        id<MTLBlitCommandEncoder> encoder = cb.blitCommandEncoder;
        if (!encoder)
            return NO;
        [encoder endEncoding];
    }
    __block unsigned callbacks = 0;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.status == MTLCommandBufferStatusCompleted && !done.error &&
            done.commandQueue == queue)
            ++callbacks;
    }];
    [cb commit];
    [cb waitUntilCompleted];
    return callbacks == 1 && cb.status == MTLCommandBufferStatusCompleted && !cb.error;
}

static BOOL rejectLocal(id<MTLCommandQueue> queue, id<MTLBuffer> buffer) {
    id<MTLBuffer> parameters = [queue.device newBufferWithLength:16 options:MTLResourceStorageModeManaged];
    if (!parameters)
        return NO;
    id<MTLCommandBuffer> command = queue.commandBuffer;
    id<MTLBlitCommandEncoder> blit = command.blitCommandEncoder;
    [blit fillBuffer:buffer range:NSMakeRange(0, 2048) value:0x41];
    [blit fillBuffer:buffer range:NSMakeRange(2048, 2048) value:0x42];
    [blit endEncoding];
    if (!failed(command, 0))
        return NO;
    memset(parameters.contents, 0, parameters.length);
    [parameters didModifyRange:NSMakeRange(0, parameters.length)];
    printf("QUEUE_LOST_WRITE bytes=%lu\n", (unsigned long)parameters.length);
    const uint8_t *bytes = buffer.contents;
    for (NSUInteger i = 0; i < buffer.length; ++i)
        if (bytes[i] != 0x31)
            return NO;
    printf("QUEUE_UNCHANGED surface=0 buffer=%lu same=1\n", (unsigned long)buffer.length);
    return YES;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        alarm(35);
        setbuf(stdout, NULL);
        if (argc != 2)
            return 1;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> buffer = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        if (!device || !queue || !buffer || !fill(queue, buffer, 0x31))
            return 2;
        printf("QUEUE_ACTIVE pid=%d entry=%llu\n", getpid(), device.registryID);
        if (!strcmp(argv[1], "local"))
            return rejectLocal(queue, buffer) ? 0 : 7;
        if (!strcmp(argv[1], "line")) {
            IOSurfaceRef image = IOSurfaceCreate((__bridge CFDictionaryRef)@{
                (__bridge NSString *)kIOSurfaceWidth: @256,
                (__bridge NSString *)kIOSurfaceHeight: @128,
                (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
                (__bridge NSString *)kIOSurfaceBytesPerRow: @1024,
                (__bridge NSString *)kIOSurfacePixelFormat: @(0x42475241),
            });
            if (!image)
                return 3;
            BOOL ok = IOSurfaceGetBytesPerRow(image) == 1024 &&
                      IOSurfaceGetAllocSize(image) >= 1024 * 128 && drawLine(queue, buffer, image);
            CFRelease(image);
            return ok ? 0 : 4;
        }
        if (!strcmp(argv[1], "hold") && getchar() != 'G')
            return 5;
        if (!synchronizeQueue(queue, NO) || !synchronizeQueue(queue, YES))
            return 8;
        for (unsigned i = 0; i < 32; ++i) {
            @autoreleasepool {
                if (i == 16 && (!synchronizeQueue(queue, YES) || !synchronizeQueue(queue, NO)))
                    return 9;
                if (!fill(queue, buffer, (uint8_t)(0x51 + 3 * i)))
                    return 6;
            }
        }
        printf("QUEUE_SURVIVED pid=%d commands=37 bytes=135168\n", getpid());
        return 0;
    }
}
