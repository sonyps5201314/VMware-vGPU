#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <unistd.h>

enum { width = 61, height = 41, row = 512, base = 256, pitch = 256, bytes = 65536 };

static uint8_t pattern(unsigned pass, unsigned y, unsigned x) {
    return (uint8_t)(pass * 139 + y * 17 + x * 23 + (x >> 3));
}

int main(void) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        alarm(40);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device)
            return 1;
        printf("SYSTEM_CLIENT pid=%d\n", getpid());
        id<MTLCommandQueue> q = device.newCommandQueue;
        id<MTLBuffer> src = [device newBufferWithLength:bytes options:MTLResourceStorageModeManaged];
        id<MTLBuffer> dst = [device newBufferWithLength:height * pitch options:MTLResourceStorageModeShared];
        if (!q || !src || !dst)
            return 2;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:width height:height mipmapped:NO];
        desc.storageMode = MTLStorageModeManaged;
        desc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> view = nil;
        for (unsigned pass = 0; pass < 2; ++pass) {
            uint8_t *p = src.contents;
            memset(p, 0xb7, bytes);
            for (unsigned y = 0; y < height; ++y)
                for (unsigned x = 0; x < 4 * width; ++x)
                    p[base + y * row + x] = pattern(pass, y, x);
            [src didModifyRange:pass ? NSMakeRange(base, height * row) : NSMakeRange(0, bytes)];
            if (!pass)
                view = [src newTextureWithDescriptor:desc offset:base bytesPerRow:row];
            if (!view || view.buffer != src || view.bufferOffset != base ||
                view.bufferBytesPerRow != row || view.width != width || view.height != height)
                return 3;
            memset(dst.contents, 0x5e, dst.length);
            id<MTLCommandBuffer> cmd = q.commandBuffer;
            id<MTLBlitCommandEncoder> blit = cmd.blitCommandEncoder;
            [blit copyFromTexture:view sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                       sourceSize:MTLSizeMake(width,height,1) toBuffer:dst destinationOffset:0
           destinationBytesPerRow:pitch destinationBytesPerImage:height * pitch];
            [blit endEncoding];
            [cmd commit];
            [cmd waitUntilCompleted];
            if (cmd.status != MTLCommandBufferStatusCompleted || cmd.error)
                return 4;
            const uint8_t *result = dst.contents;
            for (unsigned y = 0; y < height; ++y)
                for (unsigned x = 0; x < 4 * width; ++x)
                    if (result[y * pitch + x] != pattern(pass, y, x)) {
                        fprintf(stderr, "VIEW_DIFF pass=%u y=%u x=%u got=%u expected=%u\n",
                                pass, y, x, result[y * pitch + x], pattern(pass, y, x));
                        return 5;
                    }
            printf("VIEW_PIXELS pass=%u width=%u height=%u checked=%u\n",
                   pass, width, height, width * height * 4);
        }
        printf("VIEW_RESULT entry=%llu offset=%u row=%u pitch=%u\n", device.registryID,base,row,pitch);
        return 0;
    }
}
