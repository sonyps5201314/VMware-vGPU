#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <QuartzCore/CAMetalLayer.h>
#include <CommonCrypto/CommonDigest.h>
#import "Workload.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <unistd.h>

namespace {
constexpr size_t capacity = 65536;
constexpr unsigned rounds = 192;
constexpr unsigned drawStart = 96, drawFrames = 64, textureFrames = drawStart + drawFrames;
constexpr unsigned clearPhase = 80;
constexpr uint8_t metal[] = {
#include "build/Paint.inc"
};

void require(bool success, const char *where) {
    if (!success) {
        std::fprintf(stderr, "Metal 客户端失败 %s\n", where);
        _exit(2);
    }
}

struct Counters {
    std::atomic<unsigned> completed{0};
    std::atomic<unsigned> scheduled{0};
    std::atomic<unsigned> errors{0};
    std::atomic<uint64_t> gpuNs{0};
    dispatch_semaphore_t pairReady = dispatch_semaphore_create(0);
};

void track(id<MTLCommandBuffer> command, Counters *counts, unsigned index, const void *actual = nullptr,
           const void *expected = nullptr, size_t length = capacity, bool notify = false) {
    [command addScheduledHandler:^(id<MTLCommandBuffer> cb) {
      if (counts->scheduled.fetch_add(1) != index || cb.error)
          counts->errors++;
    }];
    [command addCompletedHandler:^(id<MTLCommandBuffer> cb) {
      if (counts->completed.fetch_add(1) != index || counts->scheduled.load() <= index ||
          cb.status != MTLCommandBufferStatusCompleted || cb.error)
          counts->errors++;
      const double delta = cb.GPUEndTime - cb.GPUStartTime;
      if (cb.GPUStartTime <= 0 || !std::isfinite(delta) || delta < 0)
          counts->errors++;
      else
          counts->gpuNs += std::llround(delta * 1e9);
      if (expected && std::memcmp(expected, actual, length) != 0)
          counts->errors++;
      if (expected || notify)
          dispatch_semaphore_signal(counts->pairReady);
    }];
}

struct Rect {
    unsigned x, y, width, height;
};

Rect updateRect(unsigned i) {
    if (i >= drawStart || (i >= clearPhase && i % 2 == 0))
        return {};
    if (i < clearPhase && i % 29 == 0)
        return {0, 0, 128, 128};
    if (i < clearPhase && i % 5 == 0)
        return {};
    if (i == 1)
        return {127, 127, 1, 1};
    if (i == 2)
        return {0, 17, 128, 1};
    if (i == 3)
        return {22, 0, 1, 128};
    unsigned w = 1 + i * 5 % 63, h = 1 + i * 11 % 37;
    return {i * 31 % (129 - w), i * 53 % (129 - h), w, h};
}

void checkSurface(IOSurfaceRef surface, const void *pixels, const void *expected, CC_SHA256_CTX &sha) {
    const auto stride = IOSurfaceGetBytesPerRow(surface);
    require(stride >= 512 && stride <= IOSurfaceGetAllocSize(surface) / 128, "IOSurface 行距");
    require(IOSurfaceLock(surface, 0, nullptr) == 0, "IOSurface 写锁");
    auto *dst = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surface));
    require(dst != nullptr, "IOSurface 写入基址");
    for (unsigned row = 0; row < 128; ++row)
        std::memcpy(dst + stride * row, static_cast<const uint8_t *>(pixels) + 512 * row, 512);
    require(IOSurfaceUnlock(surface, 0, nullptr) == 0, "IOSurface 写解锁");
    require(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) == 0, "IOSurface 读锁");
    auto *src = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surface));
    require(src != nullptr, "IOSurface 读取基址");
    for (unsigned row = 0; row < 128; ++row) {
        require(std::memcmp(src + stride * row, static_cast<const uint8_t *>(expected) + 512 * row,
                            512) == 0,
                "IOSurface 像素差异");
        require(CC_SHA256_Update(&sha, src + stride * row, 512) == 1, "IOSurface 摘要更新");
    }
    require(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr) == 0, "IOSurface 读解锁");
}

id<MTLRenderPipelineState> makePaint(id<MTLLibrary> library) {
    auto *desc = [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction = [library newFunctionWithName:@"cover"];
    desc.fragmentFunction = [library newFunctionWithName:@"paint"];
    require(desc.vertexFunction.device == library.device && desc.fragmentFunction.device == library.device,
            "着色器所属设备不符");
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    NSError *error = nil;
    auto state = [library.device newRenderPipelineStateWithDescriptor:desc error:&error];
    require(state && !error && state.device == library.device, "创建设备绘制管线");
    return state;
}

void drawPaint(id<MTLRenderCommandEncoder> render, id<MTLRenderPipelineState> pipeline,
               id<MTLBuffer> src, uint8_t value, uint8_t *expected, unsigned width = 128,
               unsigned height = 128, size_t base = 0) {
    const auto rotated = static_cast<uint8_t>((value << 3) | (value >> 5));
    const unsigned x = width > 128 ? width/4 + value*width/512 :
                       width == 128 ? 24 + value % 81 : 8 + value % (width - 16);
    const unsigned y = height > 128 ? height/4 + rotated*height/512 :
                       height == 128 ? 24 + rotated % 81 : 8 + rotated % (height - 16);
    const Rect areas[] = {{0, 0, x, y}, {x, 0, width - x, y}, {0, y, x, height - y},
                          {x, y, width - x, height - y}};
    const uint8_t rgba[][4] = {{value, 47, 229, 255}, {196, value, 33, 255}, {55, 199, value, 255},
                               {static_cast<uint8_t>(255 - value), 32, 111, 255}};
    auto *data = static_cast<uint8_t *>(src.contents);
    const float depth = 0.5f;
    std::memcpy(data + base, &depth, sizeof(depth));
    [render setRenderPipelineState:pipeline];
    [render setVertexBuffer:src offset:base atIndex:0];
    for (unsigned k = 0; k < 4; ++k) {
        const size_t offset = base + 256 * (k + 1);
        const auto &c = rgba[k];
        const float color[] = {c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, 1.f};
        std::memcpy(data + offset, color, sizeof(color));
        [render setFragmentBuffer:src offset:offset atIndex:0];
        const auto &r = areas[k];
        const MTLScissorRect clip = {r.x, r.y, r.width, r.height};
        [render setScissorRect:clip];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        if (!expected)
            continue;
        const uint8_t bgra[] = {c[2], c[1], c[0], c[3]};
        for (unsigned row = r.y; row < r.y + r.height; ++row)
            for (unsigned col = r.x; col < r.x + r.width; ++col)
                std::memcpy(expected + 4 * width * row + 4 * col, bgra, sizeof(bgra));
    }
}

void pumpWindow(double seconds) {
    NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:seconds];
    do {
        NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:limit
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event)
            [NSApp sendEvent:event];
        [NSApp updateWindows];
    } while (limit.timeIntervalSinceNow > 0);
}

NSWindow *paintWindow(bool tiles = false, bool metalLayer = false,
                      unsigned pixelWidth = 0, unsigned pixelHeight = 0) {
    if (!NSApp) {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
    }
    NSScreen *screen = NSScreen.mainScreen;
    require(screen && screen.frame.size.width >= 256 && screen.frame.size.height >= 256, "图形会话屏幕");
    const NSRect area = screen.visibleFrame;
    require(NSWidth(area) >= 256 && NSHeight(area) >= 256, "可见桌面不足");
    const CGFloat scale = screen.backingScaleFactor;
    const CGFloat width = pixelWidth ? pixelWidth / scale : 256;
    const CGFloat height = pixelHeight ? pixelHeight / scale : (tiles ? 192 : 256);
    require(width <= NSWidth(area) && height <= NSHeight(area), "图层超出可见桌面");
    NSRect frame = NSMakeRect(std::floor(NSMinX(area) + (NSWidth(area) - width) / 10),
                              std::floor(NSMidY(area) - height / 2), width, height);
    auto *window = [[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskBorderless
                                                 backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    window.opaque = YES;
    window.hasShadow = NO;
    window.ignoresMouseEvents = YES;
    window.level = NSFloatingWindowLevel;
    window.contentView.wantsLayer = YES;
    for (unsigned i = 0; !metalLayer && i < (tiles ? 4u : 1u); ++i) {
        CALayer *layer = [CALayer layer];
        const unsigned row = window.contentView.layer.geometryFlipped ? i / 2 : 1 - i / 2;
        layer.frame = tiles ? NSMakeRect((i % 2) * 128, row * 96, 128, 96) : window.contentView.bounds;
        layer.magnificationFilter = kCAFilterNearest;
        layer.minificationFilter = kCAFilterNearest;
        [window.contentView.layer addSublayer:layer];
    }
    [window orderFrontRegardless];
    return window;
}

void presentFrame(NSWindow *window, IOSurfaceRef surface, unsigned i) {
    auto *layer = window.contentView.layer.sublayers.lastObject;
    require(layer && window.visible, "无法显示测试窗口");
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.contents = (__bridge id)surface;
    [CATransaction commit];
    [CATransaction flush];
    pumpWindow(0.25);
    NSRect rect = window.frame;
    CGFloat scale = window.backingScaleFactor;
    std::fprintf(stderr, "METAL_PRESENT frame=%u x=%.0f y=%.0f size=%.0f surface=%u\n", i,
                 (NSMinX(rect) - NSMinX(window.screen.frame)) * scale,
                 (NSMaxY(window.screen.frame) - NSMaxY(rect)) * scale, NSWidth(rect) * scale,
                 IOSurfaceGetID(surface));
    std::fflush(stderr);
    pumpWindow(1.25);
    layer.contents = nil;
    [CATransaction flush];
    pumpWindow(0.05);
}

struct PaintObjects {
    id<MTLLibrary> library;
    id<MTLRenderPipelineState> pipeline;
};

uint64_t drawableWork(id<MTLCommandQueue> queue, uint8_t seed, unsigned frames = 6) {
    const unsigned w = [[NSBundle.mainBundle objectForInfoDictionaryKey:@"TestPixelWidth"] unsignedIntValue];
    const unsigned h = [[NSBundle.mainBundle objectForInfoDictionaryKey:@"TestPixelHeight"] unsignedIntValue];
    require((!w && !h) || (w > 128 && h > 128 && w <= 4096 && h <= 4096), "图层尺寸无效");
    auto *window = paintWindow(false, true, w, h);
    const unsigned width = w ? w : 128, height = h ? h : 128;
    auto *layer = [CAMetalLayer layer];
    auto device = queue.device;
    Counters counts;
    @try {
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = [[NSBundle.mainBundle objectForInfoDictionaryKey:@"TestFramebufferOnly"] boolValue];
        layer.drawableSize = CGSizeMake(width,height);
        layer.maximumDrawableCount = 2;
        layer.allowsNextDrawableTimeout = YES;
        layer.frame = window.contentView.bounds;
        layer.magnificationFilter = kCAFilterNearest;
        layer.minificationFilter = kCAFilterNearest;
        layer.device = device;
        [window.contentView.layer addSublayer:layer];
        [CATransaction flush];
        pumpWindow(0.2);
        std::fprintf(stderr, "LAYER_BOUND same=%d width=%.0f height=%.0f framebuffer_only=%d\n",
                     layer.device == device, layer.drawableSize.width, layer.drawableSize.height, layer.framebufferOnly);
        id<MTLBuffer> uniforms = [device newBufferWithLength:1040 options:MTLResourceStorageModeShared];
        auto data = dispatch_data_create(metal, sizeof(metal), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
        require(uniforms && library && !error, "图层渲染的顶点数据或着色器库");
        auto pipeline = makePaint(library);
        const bool compare = [[NSBundle.mainBundle objectForInfoDictionaryKey:@"TestCompareReads"] boolValue];
        for (unsigned i = 0; i < (compare ? 28u : frames); ++i)
            @autoreleasepool {
                id<CAMetalDrawable> drawable = [layer nextDrawable];
                require(drawable && drawable.layer == layer, "未获取图层绘制对象");
                auto tex = drawable.texture;
                require(tex && tex.device == device && tex.width == width && tex.height == height &&
                        tex.pixelFormat == MTLPixelFormatBGRA8Unorm, "可绘制纹理描述不符");
                require(tex.framebufferOnly == layer.framebufferOnly, "可绘制纹理使用标志错误");
                std::fprintf(stderr, "LAYER_DRAWABLE index=%u class=%s texture=%s id=%llu\n", i,
                             NSStringFromClass([drawable class]).UTF8String, NSStringFromClass([tex class]).UTF8String,
                             static_cast<unsigned long long>(drawable.drawableID));
                [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
                    std::fprintf(stderr, "LAYER_SHOWN index=%u id=%llu time=%.6f\n", i,
                                 static_cast<unsigned long long>(shown.drawableID), shown.presentedTime);
                }];
                auto command = [queue commandBuffer];
                auto *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.renderTargetWidth = width;
                pass.renderTargetHeight = height;
                pass.renderTargetArrayLength = 1;
                pass.defaultRasterSampleCount = 1;
                auto *color = pass.colorAttachments[0];
                color.texture = tex;
                color.loadAction = MTLLoadActionClear;
                color.storeAction = MTLStoreActionStore;
                color.clearColor = MTLClearColorMake(0,0,0,1);
                auto render = [command renderCommandEncoderWithDescriptor:pass];
                const unsigned frame = compare ? i/2 : i;
                drawPaint(render, pipeline, uniforms, static_cast<uint8_t>(seed + frame*37), nullptr, width, height);
                [render endEncoding];
                [command presentDrawable:drawable];
                track(command, &counts, i, nullptr, nullptr, 0, true);
                [command commit];
                require(dispatch_semaphore_wait(counts.pairReady, dispatch_time(DISPATCH_TIME_NOW,
                         5*NSEC_PER_SEC)) == 0, "图层绘制完成超时");
                [command waitUntilCompleted];
                require(!counts.errors && counts.completed == i+1 && counts.scheduled == i+1,
                        "图层命令回调错误");
                [CATransaction flush];
                pumpWindow(.25);
                if (compare)
                    continue;
                const NSRect rect = window.frame;
                const CGFloat scale = window.backingScaleFactor;
                std::fprintf(stderr, "LAYER_FRAME index=%u x=%.0f y=%.0f size=%.0f height=%.0f\n", i,
                             (NSMinX(rect)-NSMinX(window.screen.frame))*scale,
                             (NSMaxY(window.screen.frame)-NSMaxY(rect))*scale,NSWidth(rect)*scale,NSHeight(rect)*scale);
                std::fflush(stderr);
                pumpWindow(.95);
            }
    } @catch (NSException *exception) {
        std::fprintf(stderr, "LAYER_ERROR %s\n", exception.reason.UTF8String);
        return 0;
    } @finally {
        [window orderOut:nil];
        [layer removeFromSuperlayer];
        layer.device = nil;
        [CATransaction flush];
        pumpWindow(.15);
    }
    return counts.completed.load();
}

void exerciseTexture(id<MTLCommandQueue> queue, id<MTLBuffer> src, id<MTLBuffer> dst,
                     uint8_t seed, Counters &counts, bool present, PaintObjects &paint) {
    MTLTextureDescriptor *desc =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:128
                                                          height:128
                                                       mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLDevice> device = queue.device;
    auto tex = [device newTextureWithDescriptor:desc];
    require(tex && tex.device == device && tex.width == 128 && tex.height == 128 &&
                tex.storageMode == MTLStorageModePrivate && tex.pixelFormat == MTLPixelFormatBGRA8Unorm,
            "BGRA8 纹理创建");
    dispatch_data_t data = dispatch_data_create(metal, sizeof(metal), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error = nil;
    require(![device newLibraryWithData:dispatch_data_empty error:&error] && error,
            "设备没有拒绝空着色器库");
    __attribute__((objc_precise_lifetime)) id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
    require(library && library.device == device && !error, "加载 Metal 着色器库");
    auto pipeline = makePaint(library);
    paint = {library, pipeline};
    NSWindow *window = nil;
    NSDictionary *attrs = @{
        (__bridge NSString *)kIOSurfaceWidth : @128,
        (__bridge NSString *)kIOSurfaceHeight : @128,
        (__bridge NSString *)kIOSurfaceBytesPerElement : @4,
        (__bridge NSString *)kIOSurfaceBytesPerRow : @512,
        (__bridge NSString *)kIOSurfacePixelFormat : @(0x42475241)
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)attrs);
    require(surface && IOSurfaceGetWidth(surface) == 128 && IOSurfaceGetHeight(surface) == 128 &&
                IOSurfaceGetPixelFormat(surface) == 0x42475241,
            "IOSurface 创建");
    std::array<uint8_t, capacity> expected{};
    auto *input = static_cast<uint8_t *>(src.contents);
    unsigned uploaded = 0, unchanged = 0, clears = 0, surfaceReads = 0;
    CC_SHA256_CTX sha{};
    require(CC_SHA256_Init(&sha) == 1, "IOSurface 摘要初始化");
    for (unsigned i = 0; i < textureFrames; ++i)
        @autoreleasepool {
            const auto r = updateRect(i);
            unsigned stride = (r.width * 4 + 255) & ~255u;
            // 以非零值填满行尾，下次不上传时也覆盖输入区，检查私有纹理能否保留未变内容。
            std::memset(input, 0xa5 ^ i, capacity);
            std::memset(dst.contents, 0xcc, capacity);
            for (unsigned y = 0; y < r.height; ++y)
                for (unsigned x = 0; x < r.width; ++x) {
                    const unsigned u = r.x + x, v = r.y + y;
                    auto *pixel = input + y * stride + x * 4;
                    pixel[0] = seed + u * 3 + i * 17;
                    pixel[1] = v * 5 + i * 31;
                    pixel[2] = (u ^ v ^ seed) + i * 7;
                    pixel[3] = 255 - ((u + v + i) % 64);
                    std::memcpy(expected.data() + v * 512 + u * 4, pixel, 4);
                }
            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            require(cmd.device == device, "命令缓冲所属设备不符");
            const bool draw = i >= drawStart;
            const bool clear = draw || (i >= clearPhase && i % 2 == 0);
            if (clear) {
                const auto red = static_cast<uint8_t>(seed + i * 17);
                const auto green = static_cast<uint8_t>(seed * 3 + i * 5);
                const auto blue = static_cast<uint8_t>(seed ^ i);
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.renderTargetWidth = 128;
                pass.renderTargetHeight = 128;
                pass.renderTargetArrayLength = 1;
                pass.defaultRasterSampleCount = 1;
                auto *color = pass.colorAttachments[0];
                color.texture = tex;
                color.loadAction = MTLLoadActionClear;
                color.storeAction = MTLStoreActionStore;
                color.clearColor = MTLClearColorMake(red / 255.0, green / 255.0, blue / 255.0, 1);
                id<MTLRenderCommandEncoder> render = [cmd renderCommandEncoderWithDescriptor:pass];
                require(render.device == device, "渲染编码器所属设备不符");
                for (size_t j = 0; j < capacity; j += 4) {
                    expected[j] = blue;
                    expected[j + 1] = green;
                    expected[j + 2] = red;
                    expected[j + 3] = 255;
                }
                if (draw)
                    drawPaint(render, pipeline, src, seed + (i - drawStart) * 37, expected.data());
                [render endEncoding];
                ++clears;
            }
            id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
            require(blit.device == device, "拷贝编码器所属设备不符");
            if (r.width) {
                [blit copyFromBuffer:src
                           sourceOffset:0
                      sourceBytesPerRow:stride
                    sourceBytesPerImage:stride * r.height
                             sourceSize:MTLSizeMake(r.width, r.height, 1)
                              toTexture:tex
                       destinationSlice:0
                       destinationLevel:0
                      destinationOrigin:MTLOriginMake(r.x, r.y, 0)];
                uploaded += stride * r.height;
            } else if (!clear)
                ++unchanged;
            [blit copyFromTexture:tex
                             sourceSlice:0
                             sourceLevel:0
                            sourceOrigin:MTLOriginMake(0, 0, 0)
                              sourceSize:MTLSizeMake(128, 128, 1)
                                toBuffer:dst
                       destinationOffset:0
                  destinationBytesPerRow:512
                destinationBytesPerImage:capacity];
            [blit endEncoding];
            const unsigned index = 2 * rounds + i;
            track(cmd, &counts, index, dst.contents, expected.data());
            [cmd commit];
            require(dispatch_semaphore_wait(counts.pairReady,
                                            dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0,
                    "纹理回调超时");
            [cmd waitUntilCompleted];
            require(!counts.errors && counts.completed == index + 1 && counts.scheduled == index + 1,
                    "纹理回读或回调错误");
            checkSurface(surface, dst.contents, expected.data(), sha);
            ++surfaceReads;
            if (present && draw && (i - drawStart) % 21 == 0) {
                if (!window)
                    window = paintWindow();
                presentFrame(window, surface, i);
            }
        }
    [window close];
    CFRelease(surface);
    unsigned char hash[CC_SHA256_DIGEST_LENGTH]{};
    require(CC_SHA256_Final(hash, &sha) == 1, "IOSurface 摘要计算");
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1] = {};
    for (size_t j = 0; j < sizeof(hash); ++j)
        std::snprintf(hex + 2 * j, 3, "%02x", hash[j]);
    std::fprintf(stderr, "METAL_IOSURFACE sha256=%s\n", hex);
    std::fprintf(stderr,
                 "METAL_TEXTURE frames=%u unchanged=%u upload=%u checked=%zu surface_reads=%u clears=%u\n",
                 textureFrames, unchanged, uploaded, capacity * textureFrames, surfaceReads, clears);
}

constexpr unsigned firstExtra = 2 * rounds + textureFrames;
constexpr unsigned extraCommands = 15;

struct ResourceCheck {
    Counters &counts;
    unsigned submitted = 0;
    size_t checked = 0;

    void finish(id<MTLCommandBuffer> command, const void *actual, const void *expected, size_t n) {
        const unsigned index = firstExtra + submitted;
        track(command, &counts, index, actual, expected, n);
        [command commit];
        require(dispatch_semaphore_wait(counts.pairReady,
                                        dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0,
                "多资源命令超时");
        [command waitUntilCompleted];
        require(!counts.errors && counts.completed == index + 1 && counts.scheduled == index + 1 &&
                    std::memcmp(actual, expected, n) == 0,
                "多资源回读或完成顺序不符");
        ++submitted;
        checked += n;
    }
};

void exerciseBuffers(id<MTLCommandQueue> queue, uint8_t seed, ResourceCheck &test) {
    auto device = queue.device;
    constexpr auto shared = MTLResourceStorageModeShared;
    constexpr size_t lengths[] = {4096, 8192, 16384, 257, 1024, 2048};
    id<MTLBuffer> buf[6] = {};
    std::array<uint8_t, 16384> data{};
    require(![device newBufferWithLength:0 options:shared], "接受了零长度缓冲区");
    for (unsigned i = 0; i < 6; ++i)
        @autoreleasepool {
            for (size_t j = 0; j < lengths[i]; ++j)
                data[j] = seed + 13 * j + 27 * i;
            buf[i] = [device newBufferWithBytes:data.data() length:lengths[i] options:shared];
            require(buf[i] && buf[i].device == device && buf[i].length == lengths[i] &&
                        buf[i].contents != data.data() &&
                        std::memcmp(buf[i].contents, data.data(), lengths[i]) == 0,
                    "创建不同尺寸的独立缓冲区");
        }
    require(![device newBufferWithLength:4 options:shared], "超过对象数仍可分配");
    uint8_t fill = seed ^ 0xb7;
    uintptr_t old = 0;
    @autoreleasepool {
        auto command = [queue commandBuffer];
        auto encoder = [command blitCommandEncoder];
        [encoder fillBuffer:buf[1] range:NSMakeRange(0, lengths[1]) value:fill];
        [encoder endEncoding];
        data.fill(fill);
        test.finish(command, buf[1].contents, data.data(), lengths[1]);
        // contents 返回内部指针，先排空本次访问的自动释放池再检查复用。
        old = reinterpret_cast<uintptr_t>(buf[1].contents);
    }
    buf[1] = nil;
    @autoreleasepool {
        buf[1] = [device newBufferWithLength:6144 options:shared];
        data.fill(0);
        require(buf[1] && old == reinterpret_cast<uintptr_t>(buf[1].contents) &&
                    !std::memcmp(buf[1].contents, data.data(), 6144), "中间区间未正确复用或残留旧数据");
    }
    for (size_t j = 0; j < 4096; ++j)
        data[j] = seed + 13 * (j + 256) + 54;
    for (unsigned i = 0; i < 2; ++i)
        @autoreleasepool {
            auto command = [queue commandBuffer];
            auto encoder = [command blitCommandEncoder];
            id<MTLBuffer> source = buf[2 - i], target = buf[1 - i];
            const size_t to = i ? 0 : 512;
            [encoder copyFromBuffer:source sourceOffset:(i ? 512 : 256)
                           toBuffer:target destinationOffset:to size:4096];
            [encoder endEncoding];
            test.finish(command, static_cast<uint8_t *>(target.contents) + to, data.data(), 4096);
        }
    auto *partial = static_cast<uint8_t *>(buf[1].contents);
    for (size_t i = 0; i < 6144; ++i)
        require(partial[i] == (i < 512 || i >= 4608 ? 0 : data[i - 512]), "局部拷贝越界");
    for (unsigned i = 2; i < 6; ++i) {
        auto *p = static_cast<uint8_t *>(buf[i].contents);
        for (size_t j = 0; j < lengths[i]; ++j)
            require(p[j] == static_cast<uint8_t>(seed + 13 * j + 27 * i), "相邻缓冲区受影响");
    }
    for (auto &item : buf)
        item = nil;
    std::fprintf(stderr, "METAL_BUFFERS peak=8 reused=6144 copied=8192\n");
}

void exerciseImages(id<MTLCommandQueue> queue, uint8_t seed, ResourceCheck &test) {
    auto device = queue.device;
    constexpr auto shared = MTLResourceStorageModeShared;
    auto a = [device newBufferWithLength:capacity options:shared];
    auto b = [device newBufferWithLength:capacity options:shared];
    require(a && b && ![device newBufferWithLength:1 options:shared], "映射区容量不符");
    id<MTLTexture> textures[4] = {};
    auto make = [&](unsigned w, unsigned h) -> id<MTLTexture> {
        auto *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:w height:h mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        return [device newTextureWithDescriptor:desc];
    };
    require(!make(129, 32), "超过纹理尺寸限制");
    for (unsigned i = 0; i < 4; ++i)
        @autoreleasepool {
            textures[i] = make(i & 1 ? 128 : 64, i & 2 ? 64 : 32);
            require(textures[i] && textures[i].device == device, "并存纹理创建失败");
        }
    require(!make(64, 32), "超过纹理对象数仍可分配");
    std::array<uint8_t, capacity> expected{};
    constexpr unsigned order[] = {0, 1, 2, 3, 3, 2, 1, 0, 1, 3, 0, 2};
    for (unsigned step = 0; step < 12; ++step)
        @autoreleasepool {
            if (step == 8) {
                textures[1] = nil;
                textures[1] = make(64, 16);
                require(textures[1] && textures[1].height == 16, "替换纹理失败");
            }
            const unsigned slot = order[step], pattern = step == 8 ? 4 : slot;
            auto texture = textures[slot];
            const size_t w = texture.width, h = texture.height, n = w * h * 4;
            const size_t pitch = w * 4;
            const auto size = MTLSizeMake(w, h, 1);
            for (size_t i = 0; i < n; i += 4) {
                expected[i] = seed + 53 * pattern + i / 4;
                expected[i + 1] = pattern + i / pitch;
                expected[i + 2] = (seed ^ pattern) + i % pitch;
                expected[i + 3] = 255;
            }
            id<MTLBuffer> source = step & 1 ? a : b, target = step & 1 ? b : a;
            std::memset(source.contents, 0x7f, capacity);
            std::memset(target.contents, 0xcc, capacity);
            auto command = [queue commandBuffer];
            auto encoder = [command blitCommandEncoder];
            if (step < 4 || step == 8) {
                std::memcpy(static_cast<uint8_t *>(source.contents) + 256, expected.data(), n);
                [encoder copyFromBuffer:source sourceOffset:256 sourceBytesPerRow:pitch
                    sourceBytesPerImage:n sourceSize:size toTexture:texture destinationSlice:0
                    destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            }
            [encoder copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                          sourceSize:size toBuffer:target destinationOffset:512 destinationBytesPerRow:pitch
                     destinationBytesPerImage:n];
            [encoder endEncoding];
            const auto *bytes = static_cast<const uint8_t *>(target.contents);
            test.finish(command, bytes + 512, expected.data(), n);
            for (size_t i = 0; i < capacity; ++i)
                if (i < 512 || i >= 512 + n)
                    require(bytes[i] == 0xcc, "纹理回读越界");
        }
    for (auto &item : textures)
        item = nil;
    std::fprintf(stderr, "METAL_IMAGES peak=4 replaced=1 writes=5 reads=12\n");
}
constexpr unsigned lanes = 8, bursts = 48;
constexpr unsigned asyncStart = firstExtra + extraCommands;

size_t exerciseAsync(id<MTLCommandQueue> queue, id<MTLBuffer> src, id<MTLBuffer> dst,
                     uint8_t seed, Counters &counts) {
    auto *input = static_cast<uint8_t *>(src.contents);
    auto *output = static_cast<uint8_t *>(dst.contents);
    std::array<uint8_t, capacity> expected{};
    size_t checked = 0, uploaded = 0;
    const auto begin = std::chrono::steady_clock::now();
    for (unsigned round = 0; round < bursts; ++round)
        @autoreleasepool {
            id<MTLCommandBuffer> pending[lanes] = {};
            expected.fill(0xcc);
            std::memset(output, 0xcc, capacity);
            for (unsigned lane = 0; lane < lanes; ++lane) {
                const size_t size = 1024 + (round * 17 + lane * 31) % 769 * 4;
                const size_t from = lane * 8192 + 256;
                const size_t to = lane * 8192 + (round * 5 + lane * 7) % 64 * 4;
                const uint8_t value = seed + round * 7 + lane * 29;
                const unsigned index = asyncStart + round * lanes + lane;
                auto cb = [queue commandBuffer];
                require(cb && cb.device == queue.device, "异步命令创建失败");
                pending[lane] = cb;
                [cb enqueue];
                auto encoder = [cb blitCommandEncoder];
                require(encoder != nil, "异步编码器创建失败");
                if ((round + lane) & 1) {
                    for (size_t i = 0; i < size; ++i)
                        input[from + i] = value + i * 13 + i / 257;
                    std::memcpy(expected.data() + to, input + from, size);
                    [encoder copyFromBuffer:src sourceOffset:from toBuffer:dst destinationOffset:to size:size];
                    uploaded += size;
                } else {
                    std::memset(expected.data() + to, value, size);
                    [encoder fillBuffer:dst range:NSMakeRange(to, size) value:value];
                }
                [encoder endEncoding];
                track(cb, &counts, index, output + to, expected.data() + to, size);
                checked += size;
            }
            // 队首未提交时后七条必须保留在队列内。最后提交队首才允许整组退休。
            const auto start = asyncStart + round * lanes;
            for (unsigned i = lanes - 1; i != 0; --i)
                [pending[i] commit];
            require(counts.completed == start && counts.scheduled == start,
                    "未提交的队首被越过");
            [pending[0] commit];
            const auto limit = dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC);
            for (unsigned i = 0; i < lanes; ++i)
                require(dispatch_semaphore_wait(counts.pairReady, limit) == 0, "异步回调超时");
            [pending[lanes - 1] waitUntilCompleted];
            require(!counts.errors && counts.completed == start + lanes && counts.scheduled == start + lanes &&
                        !std::memcmp(output, expected.data(), capacity), "异步回读或回调顺序不符");
        }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - begin).count();
    std::fprintf(stderr, "METAL_ASYNC bursts=%u lanes=%u upload=%zu checked=%zu elapsed_us=%lld\n",
                 bursts, lanes, uploaded, checked, static_cast<long long>(elapsed));
    return checked;
}

constexpr unsigned imageStart = asyncStart + bursts * lanes;
constexpr unsigned imageRounds = 32, imageCount = 4;
constexpr unsigned imageCommands = imageRounds * imageCount * 3;

void presentTextures(const uint8_t *output, size_t step) {
    auto *window = paintWindow(true);
    NSArray<CALayer *> *layers = window.contentView.layer.sublayers;
    require(window.visible && layers.count == imageCount, "四图层窗口创建失败");
    IOSurfaceRef surfaces[imageCount] = {};
    NSDictionary *attributes = @{
        (__bridge NSString *)kIOSurfaceWidth : @64,
        (__bridge NSString *)kIOSurfaceHeight : @48,
        (__bridge NSString *)kIOSurfaceBytesPerElement : @4,
        (__bridge NSString *)kIOSurfaceBytesPerRow : @256,
        (__bridge NSString *)kIOSurfacePixelFormat : @(0x42475241)
    };
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    for (unsigned i = 0; i < imageCount; ++i) {
        IOSurfaceRef surface = surfaces[i] = IOSurfaceCreate((__bridge CFDictionaryRef)attributes);
        require(surface && IOSurfaceLock(surface, 0, nullptr) == 0, "图层表面写锁失败");
        const auto stride = IOSurfaceGetBytesPerRow(surface);
        auto *ptr = static_cast<uint8_t *>(IOSurfaceGetBaseAddress(surface));
        require(ptr && stride >= 256 && stride <= IOSurfaceGetAllocSize(surface) / 48, "图层表面行距");
        for (size_t y = 0; y < 48; ++y)
            std::memcpy(ptr + y * stride, output + i * step + y * 256, 256);
        require(IOSurfaceUnlock(surface, 0, nullptr) == 0, "图层表面解锁失败");
        layers[i].contents = (__bridge id)surface;
    }
    [CATransaction commit];
    [CATransaction flush];
    pumpWindow(0.25);
    NSRect rect = window.frame;
    CGFloat scale = window.backingScaleFactor;
    std::fprintf(stderr, "METAL_TILES frame=%u x=%.0f y=%.0f width=%.0f height=%.0f surfaces=%u,%u,%u,%u\n",
                 imageRounds - 1, (NSMinX(rect) - NSMinX(window.screen.frame)) * scale,
                 (NSMaxY(window.screen.frame) - NSMaxY(rect)) * scale,
                 NSWidth(rect) * scale, NSHeight(rect) * scale,
                 IOSurfaceGetID(surfaces[0]), IOSurfaceGetID(surfaces[1]),
                 IOSurfaceGetID(surfaces[2]), IOSurfaceGetID(surfaces[3]));
    std::fflush(stderr);
    pumpWindow(1.25);
    [window close];
    for (auto surface : surfaces)
        CFRelease(surface);
}

size_t exerciseResident(id<MTLCommandQueue> queue, id<MTLBuffer> src, id<MTLBuffer> dst,
                        id<MTLRenderPipelineState> pipeline, uint8_t seed, Counters &counts, bool present) {
    constexpr unsigned width = 64, height = 48, pitch = 4 * width, bytes = pitch * height;
    constexpr unsigned patchWidth = 11, patchHeight = 8;
    constexpr unsigned rowStride = 16384;
    static_assert(4 * (bytes + pitch * patchHeight) <= capacity && 4 * rowStride <= capacity);
    auto *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> images[imageCount] = {};
    for (auto &texture : images) {
        texture = [queue.device newTextureWithDescriptor:desc];
        require(texture && texture.device == queue.device, "驻留纹理创建失败");
    }
    auto *input = static_cast<uint8_t *>(src.contents);
    auto *output = static_cast<uint8_t *>(dst.contents);
    std::array<uint8_t, capacity> expected{};
    unsigned index = imageStart;
    const auto begin = std::chrono::steady_clock::now();
    for (unsigned frame = 0; frame < imageRounds; ++frame)
        @autoreleasepool {
            expected.fill(0xda);
            std::memset(output, 0xda, capacity);
            std::memset(input, 0xa5, capacity);
            for (unsigned pass = 0; pass < 2; ++pass) {
                const unsigned n = pass ? imageCount : 2 * imageCount;
                id<MTLCommandBuffer> group[8] = {};
                for (unsigned lane = 0; lane < n; ++lane) {
                    const unsigned slot = lane % imageCount, kind = (slot + frame) % 4;
                    const size_t base = slot * bytes, dest = slot * rowStride + 256;
                    const uint8_t v = seed + frame * 19 + slot * 43;
                    auto *pixels = expected.data() + dest;
                    auto texture = images[slot];
                    auto cb = [queue commandBuffer];
                    group[lane] = cb;
                    [cb enqueue];
                    if (pass) {
                        auto blit = [cb blitCommandEncoder];
                        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0
                                sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                                     toBuffer:dst destinationOffset:dest destinationBytesPerRow:pitch
                           destinationBytesPerImage:bytes];
                        [blit endEncoding];
                    } else if (lane >= imageCount || kind == 0) {
                        const bool patch = lane >= imageCount;
                        const unsigned x = patch ? (frame * 7 + slot * 11) % (width - patchWidth + 1) : 0;
                        const unsigned y = patch ? (frame * 13 + slot * 3) % (height - patchHeight + 1) : 0;
                        const unsigned w = patch ? patchWidth : width, h = patch ? patchHeight : height;
                        const size_t offset = patch ? bytes * imageCount + slot * pitch * patchHeight : base;
                        for (unsigned row = 0; row < h; ++row)
                            for (unsigned col = 0; col < w; ++col) {
                                auto *p = input + offset + row * pitch + col * 4;
                                p[0] = v + col * 3;
                                p[1] = v ^ row;
                                p[2] = patch ? 201 : 79;
                                p[3] = 255;
                                std::memcpy(pixels + (y + row) * pitch + 4 * (x + col), p, 4);
                            }
                        auto blit = [cb blitCommandEncoder];
                        [blit copyFromBuffer:src sourceOffset:offset sourceBytesPerRow:pitch
                          sourceBytesPerImage:pitch * h sourceSize:MTLSizeMake(w,h,1)
                                   toTexture:texture destinationSlice:0 destinationLevel:0
                           destinationOrigin:MTLOriginMake(x,y,0)];
                        [blit endEncoding];
                    } else {
                        auto *renderPass = [MTLRenderPassDescriptor renderPassDescriptor];
                        renderPass.renderTargetWidth = width;
                        renderPass.renderTargetHeight = height;
                        renderPass.renderTargetArrayLength = 1;
                        renderPass.defaultRasterSampleCount = 1;
                        auto *color = renderPass.colorAttachments[0];
                        color.texture = texture;
                        color.loadAction = MTLLoadActionClear;
                        color.storeAction = MTLStoreActionStore;
                        color.clearColor = MTLClearColorMake(v / 255.0, 31 / 255.0, (255 - v) / 255.0, 1);
                        auto encoder = [cb renderCommandEncoderWithDescriptor:renderPass];
                        if (kind == 1) {
                            const uint8_t bgra[] = {static_cast<uint8_t>(255 - v), 31, v, 255};
                            for (size_t i = 0; i < bytes; i += 4)
                                std::memcpy(pixels + i, bgra, 4);
                        } else {
                            drawPaint(encoder, pipeline, src, v, pixels, width, height, base);
                        }
                        [encoder endEncoding];
                    }
                    track(cb, &counts, index + lane, pass ? output + dest : nullptr,
                          pass ? pixels : nullptr, bytes, true);
                }
                for (unsigned lane = n; lane; --lane)
                    [group[lane-1] commit];
                const auto until = dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC);
                for (unsigned i = 0; i < n; ++i)
                    require(dispatch_semaphore_wait(counts.pairReady, until) == 0, "纹理批次完成超时");
                [group[n-1] waitUntilCompleted];
                index += n;
                require(!counts.errors && counts.scheduled == index && counts.completed == index,
                        "纹理批次回调或图像不符");
                if (!pass) {
                    for (unsigned i = 0; i < capacity; ++i)
                        require(output[i] == 0xda, "未请求读回却修改了客体目标区");
                    std::memset(input, 0x53, capacity);
                } else {
                    require(!std::memcmp(output, expected.data(), capacity), "驻留图像或边界哨兵错误");
                }
            }
        }
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - begin).count();
    std::fprintf(stderr,
                 "METAL_RESIDENT rounds=%u writes=%u reads=%u checked=%u elapsed_us=%lld\n",
                 imageRounds, imageCommands * 2 / 3, imageCommands / 3,
                 bytes * imageCount * imageRounds, static_cast<long long>(us));
    if (present)
        presentTextures(output + 256, rowStride);
    return bytes * imageCount * imageRounds;
}

uint64_t longCopies(id<MTLCommandQueue> queue, id<MTLBuffer> src, id<MTLBuffer> dst, uint8_t seed) {
    constexpr unsigned count = 2816, size = 12288;
    Counters counts;
    std::array<uint8_t, size> expected;
    CC_SHA256_CTX sha;
    require(CC_SHA256_Init(&sha) == 1, "连续复制摘要初始化");
    for (unsigned i = 0; i < count; ++i)
        @autoreleasepool {
            for (unsigned j = 0; j < size; ++j)
                expected[j] = static_cast<uint8_t>((seed + j * 17 + i * 7) ^ (i >> 8));
            const size_t source = (i * 73 % 12000) * 4;
            const size_t dest = (i * 157 % 12000) * 4;
            std::memcpy(static_cast<uint8_t *>(src.contents) + source, expected.data(), size);
            auto *output = static_cast<uint8_t *>(dst.contents) + dest;
            std::memset(output, 0xDA, size);
            auto command = [queue commandBuffer];
            auto encoder = [command blitCommandEncoder];
            [encoder copyFromBuffer:src sourceOffset:source toBuffer:dst destinationOffset:dest size:size];
            [encoder endEncoding];
            track(command, &counts, i, output, expected.data(), size);
            [command commit];
            require(dispatch_semaphore_wait(counts.pairReady,
                      dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0, "连续复制完成超时");
            [command waitUntilCompleted];
            require(!counts.errors && counts.completed == i + 1 && counts.scheduled == i + 1 &&
                    CC_SHA256_Update(&sha, output, size) == 1, "连续复制数据或回调错误");
        }
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    require(CC_SHA256_Final(hash, &sha) == 1, "连续复制摘要计算");
    std::fprintf(stderr, "METAL_LONG commands=%u copied=%u sha256=", count, count * size);
    for (auto byte : hash)
        std::fprintf(stderr, "%02x", byte);
    std::fprintf(stderr, "\n");
    return count;
}

void exercise(id<MTLCommandQueue> queue, id<MTLBuffer> src, id<MTLBuffer> dst,
              uint8_t seed, bool present) {
    require(queue && src && dst && src.contents && dst.contents, "Metal 对象创建");
    require(dst.length == capacity && src.length == capacity, "资源大小");
    std::array<uint8_t, capacity> expected;
    auto *input = static_cast<uint8_t *>(src.contents);
    for (size_t i = 0; i < capacity; ++i)
        input[i] = (i * 37 + i / 257) ^ seed;
    Counters counts;
    for (unsigned i = 0; i < rounds; ++i)
        @autoreleasepool {
            const uint8_t value = seed + i;
            const size_t from = (i * 157 % 4096) * 4;
            const size_t to = (i * 41 % 4096) * 4;
            const size_t n = 1024 + i * 4;
            input[from + 9] ^= value;
            expected.fill(value);
            std::memcpy(expected.data() + to, input + from, n);

            id<MTLCommandBuffer> first = [queue commandBuffer];
            id<MTLBlitCommandEncoder> fill = [first blitCommandEncoder];
            require(fill != nil, "填充编码器");
            [fill fillBuffer:dst range:NSMakeRange(0, capacity) value:value];
            [fill endEncoding];
            track(first, &counts, 2 * i);
            [first commit];

            id<MTLCommandBuffer> second = [queue commandBuffer];
            id<MTLBlitCommandEncoder> copy = [second blitCommandEncoder];
            require(copy != nil, "拷贝编码器");
            [copy copyFromBuffer:src sourceOffset:from toBuffer:dst destinationOffset:to size:n];
            [copy endEncoding];
            track(second, &counts, 2 * i + 1, dst.contents, expected.data());
            [second commit];
            // 等完成回调通知后才调用 waitUntilCompleted，避免等待线程代为消费完成环。
            require(dispatch_semaphore_wait(counts.pairReady,
                                            dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0,
                    "后台完成回调超时");
            [second waitUntilCompleted];
            [first waitUntilCompleted];
            require(counts.errors == 0 && counts.completed == 2 * i + 2 &&
                        counts.scheduled == 2 * i + 2,
                    "回调顺序或状态");
            require(std::memcmp(expected.data(), dst.contents, capacity) == 0, "共享缓冲区数据不一致");
            if (i == 31 && [NSBundle.mainBundle.bundleIdentifier isEqualToString:@"local.jk.PortTest"] &&
                [[NSBundle.mainBundle objectForInfoDictionaryKey:@"TestHoldAfterCopies"] boolValue]) {
                std::fprintf(stderr, "METAL_HELD completed=64 seed=%u\n", seed);
                std::fflush(stderr);
                require(getchar() == 'R', "未收到继续提交信号");
                std::fprintf(stderr, "METAL_RESUME seed=%u\n", seed);
            }
            if (i == 31 && [NSBundle.mainBundle.bundleIdentifier isEqualToString:@"local.jk.PortTest"] &&
                [[NSBundle.mainBundle objectForInfoDictionaryKey:@"TestStopAfterCopies"] boolValue]) {
                // 仅在故障验收应用中跳过正常析构，以验证另一条队列可以继续执行。
                std::fprintf(stderr, "METAL_ABANDON completed=64 seed=%u\n", seed);
                std::fflush(stderr);
                _exit(70);
            }
        }
    PaintObjects paint{};
    @autoreleasepool {
        exerciseTexture(queue, src, dst, seed, counts, present, paint);
    }
    ResourceCheck test{counts};
    @autoreleasepool {
        exerciseBuffers(queue, seed, test);
    }
    @autoreleasepool {
        exerciseImages(queue, seed, test);
    }
    require(test.submitted == extraCommands, "多资源命令总数");
    std::fprintf(stderr, "METAL_RESOURCES commands=%u checked=%zu\n", test.submitted, test.checked);
    const size_t asyncChecked = exerciseAsync(queue, src, dst, seed, counts);
    size_t imageChecked = 0;
    @autoreleasepool {
        imageChecked = exerciseResident(queue, src, dst, paint.pipeline, seed, counts, present);
    }
    std::fprintf(stderr, "METAL_QUEUE rounds=%u scheduled=%u completed=%u checked=%zu gpu_ns=%llu\n",
                 rounds, counts.scheduled.load(), counts.completed.load(),
                 (rounds + textureFrames) * capacity + test.checked + asyncChecked + imageChecked, counts.gpuNs.load());
}

}

uint64_t drawLayer(id<MTLCommandQueue> queue, uint8_t seed, unsigned frames) {
    return drawableWork(queue, seed, frames);
}

uint64_t drawSession(id<MTLDevice> device, NSBundle *bundle, uint8_t seed, bool present) {
    require(device && [device conformsToProtocol:@protocol(MTLDevice)] &&
                [NSBundle bundleForClass:device.class] == bundle && device.name.length > 0 &&
                (device.maxBufferLength == capacity || device.maxBufferLength == 1024 * 1024) &&
                [device supportsTextureSampleCount:1],
            "设备能力信息错误");
    auto threads = device.maxThreadsPerThreadgroup;
    std::fprintf(stderr, "METAL_DEVICE id=%llu threads_x=%zu threads_y=%zu threads_z=%zu "
                         "max_buffer=%zu unified=%d mac2=%d sample1=%d\n",
                 device.registryID, size_t(threads.width), size_t(threads.height), size_t(threads.depth),
                 size_t(device.maxBufferLength), device.hasUnifiedMemory, [device supportsFamily:MTLGPUFamilyMac2],
                 [device supportsTextureSampleCount:1]);
    std::fprintf(stderr, "METAL_NAME %s\n", device.name.UTF8String);
    auto queue = [device newCommandQueue];
    require(queue && queue.device == device &&
                ![device newCommandQueueWithMaxCommandBufferCount:65], "设备在途命令配额");
    if ([[NSBundle.mainBundle objectForInfoDictionaryKey:@"TestDrawable"] boolValue])
        return drawableWork(queue, seed);
    require(![device newBufferWithLength:device.maxBufferLength + 1 options:MTLResourceStorageModeShared],
            "设备缓冲上限");
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> input = [device newBufferWithLength:capacity options:MTLResourceStorageModeShared];
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> output = [device newBufferWithLength:capacity options:MTLResourceStorageModeShared];
    require(input.device == device && output.device == device && input != output, "缓冲设备错误");
    if ([NSBundle.mainBundle.bundleIdentifier isEqualToString:@"local.jk.PortTest"] &&
        [[NSBundle.mainBundle objectForInfoDictionaryKey:@"TestLongCopies"] boolValue])
        return longCopies(queue, input, output, seed);
    exercise(queue, input, output, seed, present);
    return imageStart + imageCommands;
}
