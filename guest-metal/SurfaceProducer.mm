#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#if MIX_METAL_PRODUCER
#import <Metal/Metal.h>
#endif
#include <xpc/xpc.h>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unistd.h>

namespace {
constexpr unsigned width = 511, height = 317, stride = 2112;
struct Layers {
    std::array<IOSurfaceRef, 2> images{};
    unsigned next = 0;
#if MIX_METAL_PRODUCER
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
#if MIX_DUAL
    id<MTLCommandQueue> foreground = nil;
#endif
    id<MTLTexture> targets[2] = {nil, nil};
    id<MTLBuffer> parameters = nil;
    id<MTLRenderPipelineState> pipeline = nil;
#if MIX_MULTIPLE
    id<MTLRenderPipelineState> overlay = nil;
#endif
    double elapsed = 0;

    bool setup() {
        device = MTLCreateSystemDefaultDevice();
#if MIX_MULTIPLE
        parameters = [device newBufferWithLength:16 options:MTLResourceStorageModeManaged];
        if (!parameters || parameters.device != device)
            return false;
#else
        queue = [device newCommandQueue];
        if (!queue)
            return false;
#endif
        const char *source = R"(
            #include <metal_stdlib>
            using namespace metal;
            struct Out { float4 p [[position]]; float2 params; };
            vertex Out screen(uint i [[vertex_id]], device const float4 *args [[buffer(0)]]) {
        )"
#if MIX_STRIP
        R"(
                const float2 p[] = {float2(0),float2(-1,-1),float2(1,-1),float2(-1,1),float2(1,1)};
        )"
#else
        R"(
                const float2 p[] = {float2(-1,-1),float2(3,-1),float2(-1,3)};
        )"
#endif
        R"(
                return {float4(p[i],0,1),args[0].xy};
            }
            fragment float4 paintLayer(Out v [[stage_in]]) {
                int2 xy=int2(v.p.xy);
                int frame=int(round(v.params.y));
                if (v.params.x < 0.5) {
                    int tile=(xy.x/39+xy.y/31+(frame>=3 ? 1 : 0)) & 1;
                    return float4(frame>=3 ? 66.0f : 18.0f, tile ? 105.0f : 39.0f,
                                  tile ? 141.0f : 87.0f,255.0f)/255.0f;
                }
                int dx=xy.x-(frame==0 ? 110 : frame<4 ? 254 : 396);
                int dy=xy.y-158;
                int r2=dx*dx+dy*dy;
                return float4(252,177,39,r2<2704 ? 255 : r2<5776 ? 170 : r2<9604 ? 85 : 0)/255.0f;
            }
        )";
        NSError *error = nil;
#if MIX_RETRY
        // 没有函数表的库应返回错误。随后仍用同一个设备和队列加载应用的正常着色器。
        uint64_t empty[12]{};
        std::memcpy(empty, "MTLB", 4);
        empty[2] = sizeof(empty);
        empty[9] = 88;
        empty[10] = 8;
        auto bytes = dispatch_data_create(empty, sizeof(empty), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        if ([device newLibraryWithData:bytes error:&error] ||
            ![error.domain isEqualToString:MTLLibraryErrorDomain] || error.code != MTLLibraryErrorUnsupported)
            return false;
        error = nil;
#endif
        auto lib = [device newLibraryWithSource:[NSString stringWithUTF8String:source]
                                       options:nil error:&error];
        if (!lib)
            return false;
        auto *desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"screen"];
        desc.fragmentFunction = [lib newFunctionWithName:@"paintLayer"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
#if MIX_RETRY
        @autoreleasepool {
            MTLRenderPipelineDescriptor *bad = [desc copy];
            bad.vertexFunction = desc.fragmentFunction;
            if ([device newRenderPipelineStateWithDescriptor:bad error:&error] || !error)
                return false;
        }
        error = nil;
#endif
        pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
#if MIX_MULTIPLE
        if (!pipeline || error)
            return false;
        const char *extra = R"(
            #include <metal_stdlib>
            using namespace metal;
            struct Out { float4 p [[position]]; float2 params; };
            fragment float4 overlayLayer(Out v [[stage_in]]) {
                int frame=int(round(v.params.y));
                int2 d=int2(v.p.xy)-int2(frame==0 ? 110 : frame<4 ? 254 : 396,158);
                int r2=d.x*d.x+d.y*d.y;
                return float4(252,177,39,r2<2704 ? 255 : r2<5776 ? 170 : r2<9604 ? 85 : 0)/255.0f;
            }
        )";
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:extra]
                                             options:nil error:&error];
        if (!library || error)
            return false;
        desc.fragmentFunction = [library newFunctionWithName:@"overlayLayer"];
        overlay = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!overlay || overlay == pipeline || error)
            return false;
#else
        parameters = [device newBufferWithLength:16 options:MTLResourceStorageModeManaged];
#endif
        return pipeline && parameters && !error;
    }

    bool render(unsigned plane, unsigned frame) {
        if (!device && !setup())
            return false;
        if (!targets[plane]) {
            auto *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                         width:width height:height mipmapped:NO];
            desc.storageMode = MTLStorageModeManaged;
            desc.usage = MTLTextureUsageRenderTarget;
            targets[plane] = [device newTextureWithDescriptor:desc iosurface:images[plane] plane:0];
            if (!targets[plane])
                return false;
        }
#if MIX_MULTIPLE
        if (!queue) {
            queue = [device newCommandQueue];
            if (!queue || queue.device != device)
                return false;
#if MIX_DUAL
            foreground = [device newCommandQueueWithMaxCommandBufferCount:2];
            if (!foreground || foreground.device != device || foreground == queue)
                return false;
#endif
        }
        // 第一个管线只输出背景。选择错误的管线会在真实画面中丢失前景。
        const float args[4] = {0, float(frame)};
#else
        const float args[4] = {float(plane), float(frame)};
#endif
        std::memcpy(parameters.contents, args, sizeof(args));
        [parameters didModifyRange:NSMakeRange(0,sizeof(args))];
        auto active = queue;
#if MIX_DUAL
        if (plane)
            active = foreground;
#endif
        auto command = [active commandBuffer];
        if (command.commandQueue != active)
            return false;
        auto *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = targets[plane];
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto render = [command renderCommandEncoderWithDescriptor:pass];
        if (!render)
            return false;
#if MIX_MULTIPLE
        [render setRenderPipelineState:plane ? overlay : pipeline];
#else
        [render setRenderPipelineState:pipeline];
#endif
        [render setVertexBuffer:parameters offset:0 atIndex:0];
#if MIX_STRIP
        [render drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:1 vertexCount:4];
#else
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
#endif
        [render endEncoding];
        [command commit];
        [command waitUntilCompleted];
        if (command.status != MTLCommandBufferStatusCompleted || command.error)
            return false;
        elapsed += command.GPUEndTime - command.GPUStartTime;
        return true;
    }
#endif

    ~Layers() {
        for (auto s : images)
            if (s)
                CFRelease(s);
    }

    bool paint(unsigned plane, unsigned frame) {
        auto &s = images[plane];
        if (!s) {
            NSDictionary *options = @{
                (__bridge NSString *)kIOSurfaceWidth: @(width),
                (__bridge NSString *)kIOSurfaceHeight: @(height),
                (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
                (__bridge NSString *)kIOSurfaceBytesPerRow: @(stride),
                (__bridge NSString *)kIOSurfacePixelFormat: @(0x42475241)
            };
            s = IOSurfaceCreate((__bridge CFDictionaryRef)options);
        }
        if (!s || IOSurfaceGetBytesPerRow(s) != stride || IOSurfaceGetAllocSize(s) < stride * height)
            return false;
#if MIX_METAL_PRODUCER
        return render(plane,frame);
#else
        if (IOSurfaceLock(s, 0, nullptr))
            return false;
        auto *base = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(s));
        if (base) {
            const int center = frame == 0 ? 110 : frame < 4 ? 254 : 396;
            for (int y = 0; y < int(height); ++y) {
                auto *line = base + y * stride;
                std::memset(line, 0xA5, stride);
                for (int x = 0; x < int(width); ++x) {
                    auto *p = line + x * 4;
                    if (plane == 0) {
                        const bool tile = ((x / 39) + (y / 31) + (frame >= 3)) & 1;
                        p[0] = tile ? 141 : 87;
                        p[1] = tile ? 105 : 39;
                        p[2] = frame >= 3 ? 66 : 18;
                        p[3] = 255;
                    } else {
                        const int dx = x - center, dy = y - 158;
                        const auto r2 = dx * dx + dy * dy;
                        p[0] = 39;
                        p[1] = 177;
                        p[2] = 252;
                        p[3] = r2 < 2704 ? 255 : r2 < 5776 ? 170 : r2 < 9604 ? 85 : 0;
                    }
                }
            }
        }
        return !IOSurfaceUnlock(s, 0, nullptr) && base;
#endif
    }

    bool update(uint64_t index, xpc_object_t reply) {
        if (index != next || index >= 5)
            return false;
        if ((!index || index == 3) && !paint(0, unsigned(index)))
            return false;
        if ((!index || index == 1 || index == 4) && !paint(1, unsigned(index)))
            return false;
        if (!index) {
            xpc_dictionary_set_value(reply, "background", IOSurfaceCreateXPCObject(images[0]));
            xpc_dictionary_set_value(reply, "overlay", IOSurfaceCreateXPCObject(images[1]));
        }
        xpc_dictionary_set_uint64(reply, "backgroundSeed", IOSurfaceGetSeed(images[0]));
        xpc_dictionary_set_uint64(reply, "overlaySeed", IOSurfaceGetSeed(images[1]));
#if MIX_METAL_PRODUCER
        xpc_dictionary_set_uint64(reply, "producerDevice", device.registryID);
        xpc_dictionary_set_uint64(reply, "gpuNs", static_cast<uint64_t>(elapsed * 1e9 + .5));
#if MIX_MULTIPLE
        xpc_dictionary_set_bool(reply, "resourcesBeforeQueue", true);
#endif
#endif
        ++next;
        return true;
    }
};
}

int main() {
    xpc_main([](xpc_connection_t peer) {
        const auto layers = std::make_shared<Layers>();
        xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
            @autoreleasepool {
                if (xpc_get_type(message) != XPC_TYPE_DICTIONARY)
                    return;
                auto reply = xpc_dictionary_create_reply(message);
                if (!reply)
                    return;
                const auto index = xpc_dictionary_get_uint64(message, "frame");
                xpc_dictionary_set_bool(reply, "ready", layers->update(index, reply));
                xpc_connection_send_message(peer, reply);
                if (index == 4)
                    xpc_connection_send_barrier(peer, ^{ std::exit(0); });
            }
        });
        xpc_connection_resume(peer);
    });
}
