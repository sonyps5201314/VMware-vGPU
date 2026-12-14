#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <unistd.h>

int main(void) {
    @autoreleasepool {
        alarm(30);
        setbuf(stdout,NULL);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        const NSUInteger size = 1024 * 1024;
        if (device.maxBufferLength != size ||
            [device newBufferWithLength:size+1 options:MTLResourceStorageModeShared])
            return 2;
        id<MTLCommandQueue> q = device.newCommandQueue;
        id<MTLBuffer> a = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
        if (!q || !a || !b)
            return 3;
        printf("BULK_APP pid=%d entry=%llu max=%lu\n",getpid(),device.registryID,(unsigned long)device.maxBufferLength);
        for (unsigned i=0; i<3; ++i) {
            NSUInteger first = i==0 ? 0 : i==1 ? 12 : 8;
            NSUInteger offset = i==0 ? 0 : i==1 ? 256 : 0;
            NSUInteger length = i==0 ? size : i==1 ? 600004 : 65540;
            uint8_t *src = a.contents, *dst = b.contents;
            for (NSUInteger j=0; j<size; ++j)
                src[j]=(uint8_t)(j*31+(j>>8)+i);
            memset(dst,0x55,size);
            id<MTLCommandBuffer> cmd = q.commandBuffer;
            id<MTLBlitCommandEncoder> enc = cmd.blitCommandEncoder;
            [enc copyFromBuffer:a sourceOffset:first toBuffer:b destinationOffset:offset size:length];
            [enc endEncoding];
            [cmd commit];
            [cmd waitUntilCompleted];
            if (cmd.status!=MTLCommandBufferStatusCompleted || cmd.error)
                return 4;
            for (NSUInteger j=0; j<size; ++j) {
                const uint8_t expected = j>=offset && j<offset+length ? src[first+j-offset] : 0x55;
                if (dst[j]!=expected)
                    return 5;
            }
            printf("BULK_CHECK case=%u source=%lu target=%lu bytes=%lu checked=%lu\n",
                   i,(unsigned long)first,(unsigned long)offset,(unsigned long)length,(unsigned long)size);
        }
        return 0;
    }
}
