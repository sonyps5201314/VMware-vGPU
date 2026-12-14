#import <AppKit/AppKit.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#include <xpc/xpc.h>
#include <cmath>
#include <cstdio>
#include <unistd.h>

namespace {
constexpr unsigned width = 511, height = 317;

void pump(double duration) {
    NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:duration];
    do {
        NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:limit
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event)
            [NSApp sendEvent:event];
        [NSApp updateWindows];
    } while (limit.timeIntervalSinceNow > 0);
}

bool compose(id<MTLDevice> device, CAMetalLayer *layer, NSWindow *window, xpc_connection_t producer) {
#if !MIX_MULTIPLE
    auto queue = [device newCommandQueue];
    if (!queue)
        return false;
#endif
    const char *source = R"(
        #include <metal_stdlib>
        using namespace metal;
        vertex float4 canvas(uint i [[vertex_id]]) {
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
            return float4(p[i],0,1);
        }
        fragment float4 composeLayers(float4 p [[position]],
                 texture2d<float,access::read> background [[texture(0)]],
                 texture2d<float,access::read> overlay [[texture(1)]]) {
            const uint2 xy = uint2(p.xy);
            float4 lower = background.read(xy);
            float4 upper = overlay.read(xy);
            return float4(mix(lower.rgb, upper.rgb, upper.a),1);
        }
    )";
    NSError *error = nil;
    auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:source] options:nil error:&error];
    if (!library) {
        std::fprintf(stderr, "MIX_ERROR compile %s\n", error.localizedDescription.UTF8String);
        return false;
    }
    auto *pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction = [library newFunctionWithName:@"canvas"];
    pipeline.fragmentFunction = [library newFunctionWithName:@"composeLayers"];
    pipeline.colorAttachments[0].pixelFormat = layer.pixelFormat;
    auto state = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    if (!state) {
        std::fprintf(stderr, "MIX_ERROR pipeline %s\n", error.localizedDescription.UTF8String);
        return false;
    }
#if MIX_MULTIPLE
    auto queue = [device newCommandQueue];
    if (!queue || queue.device != device)
        return false;
#endif
#if MIX_DUAL
    auto alternate = [device newCommandQueueWithMaxCommandBufferCount:3];
    if (!alternate || alternate.device != device || alternate == queue)
        return false;
#endif
    id<MTLTexture> textures[2] = {nil,nil};
    for (unsigned i = 0; i < 5; ++i) {
        @autoreleasepool {
            auto msg = xpc_dictionary_create_empty();
            xpc_dictionary_set_uint64(msg, "frame", i);
            auto reply = xpc_connection_send_message_with_reply_sync(producer, msg);
            if (!reply || xpc_get_type(reply) != XPC_TYPE_DICTIONARY || !xpc_dictionary_get_bool(reply, "ready")) {
                std::fprintf(stderr, "MIX_ERROR producer frame=%u\n", i);
                return false;
            }
            if (i == 0) {
#if MIX_MULTIPLE
                if (!xpc_dictionary_get_bool(reply, "resourcesBeforeQueue"))
                    return false;
                std::fprintf(stderr, "MIX_RESOURCES_FIRST producer=%d\n", xpc_connection_get_pid(producer));
#endif
                auto *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                      width:width height:height mipmapped:NO];
                desc.storageMode = MTLStorageModeManaged;
                desc.usage = MTLTextureUsageShaderRead;
                for (unsigned j = 0; j < 2; ++j) {
                    auto handle = xpc_dictionary_get_value(reply, j ? "overlay" : "background");
                    IOSurfaceRef s = handle ? IOSurfaceLookupFromXPCObject(handle) : nullptr;
                    if (!s)
                        return false;
                    textures[j] = [device newTextureWithDescriptor:desc iosurface:s plane:0];
                    const bool valid = textures[j] && textures[j].iosurface == s &&
                        textures[j].textureType == MTLTextureType2D && textures[j].device == device &&
                        textures[j].usage == MTLTextureUsageShaderRead;
                    std::fprintf(stderr, "MIX_INPUT slot=%u surface=%u producer=%d valid=%d\n",
                                 j, IOSurfaceGetID(s), xpc_connection_get_pid(producer), valid);
                    CFRelease(s);
                    if (!valid)
                        return false;
                }
            }
            std::fprintf(stderr, "MIX_SEED index=%u background=%llu overlay=%llu\n", i,
                         xpc_dictionary_get_uint64(reply,"backgroundSeed"), xpc_dictionary_get_uint64(reply,"overlaySeed"));
            std::fprintf(stderr, "MIX_PRODUCER index=%u entry=%llu gpu_ns=%llu\n", i,
                         xpc_dictionary_get_uint64(reply,"producerDevice"), xpc_dictionary_get_uint64(reply,"gpuNs"));
            auto active = queue;
#if MIX_DUAL
            if (i % 2)
                active = alternate;
#endif
            auto command = [active commandBuffer];
            auto drawable = [layer nextDrawable];
            if (!command || command.commandQueue != active || !drawable)
                return false;
            auto *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            auto *target = pass.colorAttachments[0];
            target.texture = drawable.texture;
            target.loadAction = MTLLoadActionClear;
            target.storeAction = MTLStoreActionStore;
            target.clearColor = MTLClearColorMake(0,0,0,1);
            auto encoder = [command renderCommandEncoderWithDescriptor:pass];
            if (!encoder)
                return false;
            [encoder setRenderPipelineState:state];
            [encoder setFragmentTexture:textures[0] atIndex:0];
            [encoder setFragmentTexture:textures[1] atIndex:1];
#if MIX_STRIP
            [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:1 vertexCount:4];
#else
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
#endif
            [encoder endEncoding];
            [command presentDrawable:drawable];
            [command commit];
            [command waitUntilCompleted];
            if (command.status != MTLCommandBufferStatusCompleted || command.error)
                return false;
            [CATransaction flush];
            pump(.3);
            const CGFloat scale = window.backingScaleFactor;
            const NSRect rect = window.frame;
            std::fprintf(stderr, "MIX_FRAME index=%u x=%.0f y=%.0f width=%.0f height=%.0f\n",i,
                (NSMinX(rect)-NSMinX(window.screen.frame))*scale,
                (NSMaxY(window.screen.frame)-NSMaxY(rect))*scale, NSWidth(rect)*scale,NSHeight(rect)*scale);
            std::fflush(stderr);
            pump(1.0);
        }
    }
    return true;
}
}

int main() {
    @autoreleasepool {
        alarm(32);
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
#if MIX_PRIMARY
        CGDirectDisplayID display = CGMainDisplayID();
        id<MTLDevice> device = CGDirectDisplayCopyCurrentMetalDevice(display);
        std::fprintf(stderr, "MIX_PRIMARY display=%u entry=%llu\n", display, device.registryID);
#else
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
#endif
        std::fprintf(stderr, "MIX_CLIENT pid=%d entry=%llu\n", getpid(),device.registryID);
        if (!device)
            return 2;
        auto *screen = NSScreen.mainScreen;
        CGFloat scale = screen.backingScaleFactor;
        if (!screen || scale != 1)
            return 3;
        const NSRect rect = NSMakeRect(std::floor(NSMidX(screen.visibleFrame)-width/2.0),
                                       std::floor(NSMidY(screen.visibleFrame)-height/2.0),width,height);
        auto *window = [[NSWindow alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered defer:NO];
        window.releasedWhenClosed = NO;
        window.hasShadow = NO;
        window.opaque = YES;
        window.level = NSFloatingWindowLevel;
        window.contentView.wantsLayer = YES;
        auto *layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = YES;
        layer.maximumDrawableCount = 2;
        layer.drawableSize = CGSizeMake(width,height);
        layer.frame = window.contentView.bounds;
        [window.contentView.layer addSublayer:layer];
        [window orderFrontRegardless];
        [CATransaction flush];
        pump(.2);
        auto channel = xpc_connection_create("local.jk.SurfaceProducer", nullptr);
        xpc_connection_set_event_handler(channel, ^(xpc_object_t) {});
        xpc_connection_resume(channel);
        bool result = false;
        @try {
            result = compose(device,layer,window,channel);
        } @catch(NSException *e) {
            std::fprintf(stderr,"MIX_ERROR %s\n",e.reason.UTF8String);
        } @finally {
            xpc_connection_cancel(channel);
            [window orderOut:nil];
            [layer removeFromSuperlayer];
            layer.device = nil;
            [CATransaction flush];
            pump(.2);
        }
        std::fprintf(stderr,"MIX_FINISH success=%d\n",result);
        return result ? 0 : 4;
    }
}
