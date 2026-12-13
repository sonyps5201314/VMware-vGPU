#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <CommonCrypto/CommonDigest.h>
#import "JKMetalSession.h"
#include <array>
#include <atomic>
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
           const void *expected = nullptr) {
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
      if (expected) {
          if (std::memcmp(expected, actual, capacity) != 0)
              counts->errors++;
          dispatch_semaphore_signal(counts->pairReady);
      }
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
               id<MTLBuffer> src, uint8_t value, uint8_t *expected) {
    const unsigned x = 24 + value % 81, y = 24 + static_cast<uint8_t>((value << 3) | (value >> 5)) % 81;
    const Rect areas[] = {{0, 0, x, y}, {x, 0, 128 - x, y}, {0, y, x, 128 - y}, {x, y, 128 - x, 128 - y}};
    const uint8_t rgba[][4] = {{value, 47, 229, 255}, {196, value, 33, 255}, {55, 199, value, 255},
                               {static_cast<uint8_t>(255 - value), 32, 111, 255}};
    auto *data = static_cast<uint8_t *>(src.contents);
    const float depth = 0.5f;
    std::memcpy(data, &depth, sizeof(depth));
    [render setRenderPipelineState:pipeline];
    [render setVertexBuffer:src offset:0 atIndex:0];
    for (unsigned k = 0; k < 4; ++k) {
        const unsigned offset = 256 * (k + 1);
        const auto &c = rgba[k];
        const float color[] = {c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, 1.f};
        std::memcpy(data + offset, color, sizeof(color));
        [render setFragmentBuffer:src offset:offset atIndex:0];
        const auto &r = areas[k];
        const MTLScissorRect clip = {r.x, r.y, r.width, r.height};
        [render setScissorRect:clip];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        const uint8_t bgra[] = {c[2], c[1], c[0], c[3]};
        for (unsigned row = r.y; row < r.y + r.height; ++row)
            for (unsigned col = r.x; col < r.x + r.width; ++col)
                std::memcpy(expected + 512 * row + 4 * col, bgra, sizeof(bgra));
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

NSWindow *paintWindow() {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    NSScreen *screen = NSScreen.mainScreen;
    require(screen && screen.frame.size.width >= 256 && screen.frame.size.height >= 256, "图形会话屏幕");
    const NSRect area = screen.visibleFrame;
    require(NSWidth(area) >= 256 && NSHeight(area) >= 256, "可见桌面不足");
    NSRect frame = NSMakeRect(std::floor(NSMinX(area) + (NSWidth(area) - 256) / 10),
                              std::floor(NSMidY(area) - 128), 256, 256);
    auto *window = [[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskBorderless
                                                 backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    window.opaque = YES;
    window.hasShadow = NO;
    window.ignoresMouseEvents = YES;
    window.level = NSFloatingWindowLevel;
    window.contentView.wantsLayer = YES;
    CALayer *layer = [CALayer layer];
    layer.frame = window.contentView.bounds;
    layer.magnificationFilter = kCAFilterNearest;
    layer.minificationFilter = kCAFilterNearest;
    [window.contentView.layer addSublayer:layer];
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

void exerciseTexture(id<MTLCommandQueue> queue, id<MTLBuffer> src, id<MTLBuffer> dst,
                     uint8_t seed, Counters &counts, bool present) {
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
        }
    exerciseTexture(queue, src, dst, seed, counts, present);
    std::fprintf(stderr, "METAL_QUEUE rounds=%u scheduled=%u completed=%u checked=%zu gpu_ns=%llu\n",
                 rounds, counts.scheduled.load(), counts.completed.load(),
                 (rounds + textureFrames) * capacity, counts.gpuNs.load());
}

uint64_t drawSession(id<MTLDevice> device, NSBundle *bundle, uint8_t seed, bool present) {
    require(device && [device conformsToProtocol:@protocol(MTLDevice)] &&
                [NSBundle bundleForClass:device.class] == bundle && device.name.length > 0 &&
                device.maxBufferLength == capacity && [device supportsTextureSampleCount:1],
            "设备能力信息错误");
    auto threads = device.maxThreadsPerThreadgroup;
    std::fprintf(stderr, "METAL_DEVICE id=%llu threads_x=%zu threads_y=%zu threads_z=%zu "
                         "max_buffer=%zu unified=%d mac2=%d sample1=%d\n",
                 device.registryID, size_t(threads.width), size_t(threads.height), size_t(threads.depth),
                 size_t(device.maxBufferLength), device.hasUnifiedMemory, [device supportsFamily:MTLGPUFamilyMac2],
                 [device supportsTextureSampleCount:1]);
    std::fprintf(stderr, "METAL_NAME %s\n", device.name.UTF8String);
    auto queue = [device newCommandQueue];
    require(queue && queue.device == device && ![device newCommandQueue], "设备队列配额");
    require(![device newBufferWithLength:capacity + 1 options:MTLResourceStorageModeShared],
            "设备缓冲上限");
    auto input = [device newBufferWithLength:capacity options:MTLResourceStorageModeShared];
    auto output = [device newBufferWithLength:capacity options:MTLResourceStorageModeShared];
    require(input.device == device && output.device == device && input != output, "缓冲设备错误");
    exercise(queue, input, output, seed, present);
    return 2 * rounds + textureFrames;
}
}

int main(int argc, char **argv) {
    alarm(90);
    const bool direct = argc == 4 && (!std::strcmp(argv[1], "--direct-iokit") ||
                                      !std::strcmp(argv[1], "--direct-accelerator"));
    require(direct || argc == 2, "命令行参数");
    @autoreleasepool {
        NSBundle *app = NSBundle.mainBundle;
        NSString *dir = direct ? app.builtInPlugInsPath :
            NSProcessInfo.processInfo.arguments.firstObject.stringByDeletingLastPathComponent;
        NSBundle *bundle = [NSBundle bundleWithPath:[dir stringByAppendingPathComponent:@"JKWindow.bundle"]];
        NSError *error = nil;
        require(bundle && [bundle loadAndReturnError:&error], "加载 JKWindow 设备插件");
        Class<JKMetalSession> plugin = bundle.principalClass;
        require(plugin && [NSBundle bundleForClass:plugin] == bundle &&
                    [bundle.principalClass conformsToProtocol:@protocol(JKMetalSession)], "设备插件入口错误");
        if (direct) {
            require([app.bundleIdentifier isEqualToString:@"local.jk.WindowTest"], "请从开发应用启动");
            require(freopen("/dev/null", "r", stdin) && freopen("/dev/null", "w", stdout),
                    "断开标准输入输出");
            std::fprintf(stderr, "METAL_APP pid=%d detached=1\n", getpid());
            const bool accelerator = !std::strcmp(argv[1], "--direct-accelerator");
            id<JKRemoteDevice> device = [plugin newDeviceAtAddress:argv[2] host:argv[3] accelerator:accelerator];
            require(device && device.sessionSeed, "VMnet 设备初始化失败");
            uint64_t expected;
            @autoreleasepool {
                expected = drawSession(device, bundle, device.sessionSeed, true);
            }
            require([device endSession] == expected && [device endSession] == 0, "远程会话收尾异常");
            std::fprintf(stderr, "RGFXPASS\n");
            return 0;
        }
        return [plugin runMode:argv[1] work:^uint64_t(id<MTLDevice> device, uint8_t seed, bool present) {
          return drawSession(device, bundle, seed, present);
        }];
    }
}
