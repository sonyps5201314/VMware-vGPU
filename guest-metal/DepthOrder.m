#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <unistd.h>

static BOOL render(id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pipeline,
                   id<MTLDepthStencilState> state, id<MTLTexture> depth, id<MTLTexture> color,
                   IOSurfaceRef surface, unsigned test, NSUInteger first, NSUInteger count,
                   MTLLoadAction load, MTLStoreAction store, uint32_t expected) {
    id<MTLCommandBuffer> cmd = queue.commandBuffer;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = color;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0,1,0,1);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.clearDepth = 1;
    pass.depthAttachment.loadAction = load;
    pass.depthAttachment.storeAction = store;
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
    if (!enc)
        return NO;
    [enc setRenderPipelineState:pipeline];
    [enc setDepthStencilState:state];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:first vertexCount:count];
    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.status != MTLCommandBufferStatusCompleted || cmd.error ||
        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL))
        return NO;
    const uint32_t *px = IOSurfaceGetBaseAddress(surface);
    unsigned errors = 0;
    for (unsigned i = 0; i < 256 * 128; ++i)
        errors += px[i] != expected;
    uint32_t center = px[64*256+128];
    if (IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL))
        return NO;
    printf("DEPTH_CHECK format=%lu case=%u expected=%u center=%u checked=32768 errors=%u\n",
           (unsigned long)depth.pixelFormat,test,expected,center,errors);
    return !errors;
}

static BOOL exercise(id<MTLCommandQueue> q, id<MTLLibrary> library, IOSurfaceRef image,
                     id<MTLTexture> color, MTLPixelFormat format) {
    id<MTLDevice> d = q.device;
    MTLRenderPipelineDescriptor *pipe = [MTLRenderPipelineDescriptor new];
    pipe.vertexFunction = [library newFunctionWithName:@"layerVertex"];
    pipe.fragmentFunction = [library newFunctionWithName:@"layerColor"];
    pipe.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pipe.depthAttachmentPixelFormat = format;
    NSError *error = nil;
    id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pipe error:&error];
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                      width:256 height:128 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> z = [d newTextureWithDescriptor:desc];
    MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
    ds.depthCompareFunction = MTLCompareFunctionLess;
    ds.depthWriteEnabled = YES;
    id<MTLDepthStencilState> less = [d newDepthStencilStateWithDescriptor:ds];
    ds.depthWriteEnabled = NO;
    id<MTLDepthStencilState> read = [d newDepthStencilStateWithDescriptor:ds];
    ds.depthWriteEnabled = YES;
    ds.depthCompareFunction = MTLCompareFunctionAlways;
    id<MTLDepthStencilState> always = [d newDepthStencilStateWithDescriptor:ds];
    if (!p || error || !z || !less || !read || !always) {
        fprintf(stderr, "DEPTH_SETUP format=%lu pipeline=%d texture=%d states=%d error=%s\n",
                (unsigned long)format,p!=nil,z!=nil,less && read && always,error.localizedDescription.UTF8String);
        return NO;
    }
    const uint32_t red = 0xffff0000, blue = 0xff0000ff, green = 0xff00ff00;
    return render(q,p,less,z,color,image,0,0,6,MTLLoadActionClear,MTLStoreActionDontCare,red) &&
           render(q,p,read,z,color,image,1,0,6,MTLLoadActionClear,MTLStoreActionDontCare,blue) &&
           render(q,p,always,z,color,image,2,0,6,MTLLoadActionClear,MTLStoreActionDontCare,blue) &&
           render(q,p,less,z,color,image,3,0,3,MTLLoadActionClear,MTLStoreActionStore,red) &&
           render(q,p,less,z,color,image,4,3,3,MTLLoadActionLoad,MTLStoreActionDontCare,green) &&
           render(q,p,less,z,color,image,5,3,3,MTLLoadActionClear,MTLStoreActionDontCare,blue);
}

int main(void) {
    @autoreleasepool {
        alarm(28);
        setbuf(stdout,NULL);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        printf("DEPTH_APP pid=%d entry=%llu\n",getpid(),device.registryID);
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct Out { float4 pos [[position]]; float4 color; };\n"
            "vertex Out layerVertex(uint i [[vertex_id]]) {"
            " const float2 p[]={float2(-1,-1),float2(3,-1),float2(-1,3)};"
            " return {float4(p[i%3],i<3 ? 0.25f:0.75f,1), i<3 ? float4(1,0,0,1):float4(0,0,1,1)}; }\n"
            "fragment float4 layerColor(Out v [[stage_in]]) { return v.color; }\n";
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library || error || !queue)
            return 2;
        IOSurfaceRef image = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (__bridge NSString *)kIOSurfaceWidth:@256,
            (__bridge NSString *)kIOSurfaceHeight:@128,
            (__bridge NSString *)kIOSurfaceBytesPerElement:@4,
            (__bridge NSString *)kIOSurfaceBytesPerRow:@1024,
            (__bridge NSString *)kIOSurfacePixelFormat:@(0x42475241)
        });
        if (!image || IOSurfaceGetBytesPerRow(image)!=1024 || IOSurfaceGetAllocSize(image)<131072)
            return 3;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                     width:256 height:128 mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget;
        desc.storageMode = MTLStorageModeManaged;
        id<MTLTexture> color = [device newTextureWithDescriptor:desc iosurface:image plane:0];
        BOOL passed = color && exercise(queue,library,image,color,MTLPixelFormatDepth16Unorm)
                           && exercise(queue,library,image,color,MTLPixelFormatDepth32Float);
        CFRelease(image);
        return passed ? 0 : 4;
    }
}
